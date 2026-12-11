// Desktop test runner for the wallet crypto layer.
// Build: sim/build_test.sh -> /tmp/kisstest
// Step 1: BIP39/BIP32 selftest. Step 4: BIP84 session addresses + descriptor,
// checked against the vectors published in BIP84 itself (dev mnemonic, no passphrase).
#include <stdio.h>
#include <string.h>
#include "kiss_crypto.h"
#include "kiss_simpath.h"  // the scratch, and the lock on it
#include "kiss_sp.h"   // sp_schnorr_sign: the second secp context
#include "kiss_psbt.h"
#include "kiss_cardwallet.h"
#include "kiss_usage.h"
#include "kiss_payee.h"
#include "qr_transport.h"
#include "sign_vectors.h"   // golden signatures, independently computed (embit)
#include "boot_sign_vectors.h"  // the two the device re-signs at boot
#include "bip461_vectors.h"

#include <wally_bip32.h>
#include <wally_bip39.h>
#include <wally_address.h>
#include <wally_crypto.h>
#include <wally_map.h>
#include <wally_psbt.h>
#include <wally_psbt_members.h>
#include <wally_script.h>
#include <wally_transaction.h>

static int fails;

// sim/test_qr.c — step 6 QR transport tests (returns its own fail count)
int test_qr_transport(const uint8_t *psbt, size_t psbt_len);
// sim/test_seed.c — step 7 seed layer (runs FIRST; leaves the dev seed stored)
int test_seed_layer(void);
int test_backup_layer(void);
// sim/test_sp.c — step 8 silent payments (BIP352/374/375)
int test_sp(void);
int test_ecash(void);
// sim/test_msgsign.c — a message signed at one of the signer's own addresses
int test_msgsign(void);
// sim/test_sdseed.c — the sealed blob SD-card storage writes
int test_sdseed_layer(void);
// sim/test_kef.c — the password-locked KEF backup envelope
int test_kef(void);
int test_satocard(void);
int test_ccid(void);
// sim/test_fido.c — FIDO2 hmac-secret over the smartcard path
int test_fido(void);
int test_satocard_open_session(void);
void test_satocard_fault(int fault);
// sim/test_duress.c — the duress unlock stroke classifier
int test_duress(void);
int test_gword(void);
int test_coverword(void);
// sim/test_touch.c -- the touch cache's edges, points and age cap
int test_touch(void);
int test_rehearse(void);
// sim/test_passedit.c: insert/delete at the passphrase caret
int test_passedit(void);
// sim/test_tapent.c — the tap-entropy fold, debounce and three-way mix
int test_tapent(void);
// sim/test_cament.c: what a camera frame earns, and the fold into the chain
int test_cament(void);
// sim/test_art.c — the baked-art RLE decoder, cross-checked against the baker
int test_art(void);
// sim/test_dice.c — the dice-entropy digit buffer + SHA256 recipe
int test_dice(void);
int test_rngq(void);

// sim/test_lastword.c — the checksum valid last word enumeration (cards mode)
int test_lastword(void);
// sim/test_cards_q.c — whether the owner's own words are worth a seed
int test_cards_q(void);
// sim/test_usage.c — the coordinator's address usage payload
int test_usage(void);
// sim/test_defrow.c — the in-place definition's lane arithmetic
int test_defrow(void);
// sim/test_fw.c — SD firmware update: version ordering and image descriptors
int test_fw(void);
// sim/test_pq.c — SLH-DSA against NIST's own FIPS 205 vectors
int test_pq(void);
// sim/test_psbt_attacks.c — PSBTs built to make the signer misreport
int test_psbt_attacks(void);
// sim/test_psbt_export.c — the trimmed copy a signed PSBT leaves by QR
int test_psbt_export(void);

static void chk(const char *name, const char *got, const char *want) {
    if (got && strcmp(got, want) == 0) {
        printf("PASS: %s -> %s\n", name, got);
    } else {
        printf("FAIL: %s\n  got  %s\n  want %s\n", name, got ? got : "(null)", want);
        fails++;
    }
}

static void chki(const char *name, long long got, long long want) {
    if (got == want) {
        printf("PASS: %s -> %lld\n", name, got);
    } else {
        printf("FAIL: %s\n  got  %lld\n  want %lld\n", name, got, want);
        fails++;
    }
}

static void chkb(const char *name, int ok) {
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); fails++; }
}

// ---- step 5 fixtures: build test PSBTs with libwally itself (independent of
// the code under test). Dev wallet, 1 P2WPKH input at 0/0 (100000 sats),
// out0 = 60000 to an external p2wpkh, out1 = change at 1/0. ----
#define H BIP32_INITIAL_HARDENED_CHILD
enum {
    MUT_NONE      = 0,
    MUT_NO_UTXO   = 1,   // strip witness_utxo -> input amount unverifiable -> STOP
    MUT_FAKE_CHG  = 2,   // change keypath claims 1/0 but script pays elsewhere -> STOP
    MUT_SIGHASH   = 4,   // SIGHASH_SINGLE -> STOP (v1 signs ALL only)
    MUT_UNKNOWN   = 8,   // proprietary input field -> CAUTION + counted
    MUT_HIGH_FEE  = 16,  // shrink change so fee dwarfs the send -> CAUTION
    MUT_TESTNET   = 32,  // keypaths at m/84h/1h/0h -> valid only in testnet mode
    MUT_OPRETURN  = 64,  // out0 is an OP_RETURN blob -> no address to verify -> STOP
    MUT_HARD_IDX  = 128, // change at m/84h/0h/0h/1/0h -- OUR key, re-derives fine,
                         // and no xpub on earth can derive it back -> STOP
    MUT_CONSOLID  = 256, // every output is change: a self-consolidation, the one
                         // shape the old fee-share test skipped entirely
    MUT_BAD_KP_PUB = 512, // correct fingerprint/path under a different valid pubkey
};

static struct ext_key t_master, t_k00, t_k10;   // full-path keys (pub_key valid)
static struct ext_key t_k00t, t_k10t;           // testnet: m/84h/1h/0h/{0,1}/0
static uint8_t t_fp[4];
static uint8_t t_ext_spk[22];
static char    t_ext_addr[92];

static int fixture_keys(void) {
    uint8_t seed[BIP39_SEED_LEN_512]; size_t sl = 0;
    if (bip39_mnemonic_to_seed(
            "abandon abandon abandon abandon abandon abandon "
            "abandon abandon abandon abandon abandon about",
            NULL, seed, sizeof seed, &sl) != WALLY_OK) return 1;
    if (bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0, &t_master) != WALLY_OK) return 2;
    if (bip32_key_get_fingerprint(&t_master, t_fp, sizeof t_fp) != WALLY_OK) return 3;
    const uint32_t p00[5] = {H + 84, H, H, 0, 0}, p10[5] = {H + 84, H, H, 1, 0};
    if (bip32_key_from_parent_path(&t_master, p00, 5, BIP32_FLAG_KEY_PRIVATE, &t_k00) != WALLY_OK) return 4;
    if (bip32_key_from_parent_path(&t_master, p10, 5, BIP32_FLAG_KEY_PRIVATE, &t_k10) != WALLY_OK) return 5;
    const uint32_t q00[5] = {H + 84, H + 1, H, 0, 0}, q10[5] = {H + 84, H + 1, H, 1, 0};
    if (bip32_key_from_parent_path(&t_master, q00, 5, BIP32_FLAG_KEY_PRIVATE, &t_k00t) != WALLY_OK) return 7;
    if (bip32_key_from_parent_path(&t_master, q10, 5, BIP32_FLAG_KEY_PRIVATE, &t_k10t) != WALLY_OK) return 8;
    t_ext_spk[0] = 0x00; t_ext_spk[1] = 0x14;
    memset(t_ext_spk + 2, 0x11, 20);
    char *a = NULL;
    if (wally_addr_segwit_from_bytes(t_ext_spk, 22, "bc", 0, &a) != WALLY_OK) return 6;
    snprintf(t_ext_addr, sizeof t_ext_addr, "%s", a);
    wally_free_string(a);
    return 0;
}

static void p2wpkh_spk(const uint8_t pub[33], uint8_t spk[22]) {
    size_t w = 0;
    wally_witness_program_from_bytes(pub, 33, WALLY_SCRIPT_HASH160, spk, 22, &w);
}

static size_t mk_psbt(int mut, uint8_t *out, size_t outsz) {
    uint8_t txid[32]; memset(txid, 0xAA, sizeof txid);
    const struct ext_key *k00 = (mut & MUT_TESTNET) ? &t_k00t : &t_k00;
    const struct ext_key *k10 = (mut & MUT_TESTNET) ? &t_k10t : &t_k10;
    uint32_t coin = (mut & MUT_TESTNET) ? H + 1 : H;
    uint8_t in_spk[22], chg_spk[22];
    p2wpkh_spk(k00->pub_key, in_spk);
    if (mut & MUT_FAKE_CHG) {
        chg_spk[0] = 0x00; chg_spk[1] = 0x14; memset(chg_spk + 2, 0x22, 20);
    } else {
        p2wpkh_spk(k10->pub_key, chg_spk);
    }
    uint64_t chg_sats = (mut & (MUT_HIGH_FEE | MUT_CONSOLID)) ? 5000 : 39000;  // fee 35000 vs 1000

    // A hardened address index. The key IS ours and bip32 derives it happily
    // from the private master, which is exactly why the path check has to be
    // the thing that refuses it.
    struct ext_key khard;
    const uint32_t coin_h = (mut & MUT_TESTNET) ? H + 1 : H;
    const uint32_t p10h[5] = {H + 84, coin_h, H, 1, H};
    if (mut & MUT_HARD_IDX) {
        bip32_key_from_parent_path(&t_master, p10h, 5, BIP32_FLAG_KEY_PRIVATE, &khard);
        p2wpkh_spk(khard.pub_key, chg_spk);
    }

    struct wally_tx *tx = NULL;
    wally_tx_init_alloc(2, 0, 1, 2, &tx);
    wally_tx_add_raw_input(tx, txid, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);  // RBF seq
    if (mut & MUT_OPRETURN) {            // OP_RETURN blob: no address to show
        const uint8_t opret[10] = {0x6A, 0x08, 0xDE, 0xAD, 0xBE, 0xEF, 0xDE, 0xAD, 0xBE, 0xEF};
        wally_tx_add_raw_output(tx, 60000, opret, sizeof opret, 0);
    } else if (mut & MUT_CONSOLID) {     // out0 pays our own receive branch too
        wally_tx_add_raw_output(tx, 60000, in_spk, 22, 0);
    } else {
        wally_tx_add_raw_output(tx, 60000, t_ext_spk, 22, 0);
    }
    wally_tx_add_raw_output(tx, chg_sats, chg_spk, 22, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, 1, 2, 1, 0, &p);
    wally_psbt_set_global_tx(p, tx);

    if (!(mut & MUT_NO_UTXO)) {
        struct wally_tx_output *utxo = NULL;
        wally_tx_output_init_alloc(100000, in_spk, 22, &utxo);
        wally_psbt_set_input_witness_utxo(p, 0, utxo);
        wally_tx_output_free(utxo);
    }

    const uint32_t p00[5] = {H + 84, coin, H, 0, 0}, p10[5] = {H + 84, coin, H, 1, 0};
    struct wally_map *m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, (mut & MUT_BAD_KP_PUB) ? k10->pub_key : k00->pub_key,
                          33, t_fp, 4, p00, 5);
    wally_psbt_set_input_keypaths(p, 0, m);
    wally_map_free(m);
    if (mut & MUT_CONSOLID) {            // out0 needs its own keypath to count
        m = NULL;                        // as change rather than as a recipient
        wally_map_keypath_public_key_init_alloc(1, &m);
        wally_map_keypath_add(m, k00->pub_key, 33, t_fp, 4, p00, 5);
        wally_psbt_set_output_keypaths(p, 0, m);
        wally_map_free(m);
    }
    m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    if (mut & MUT_HARD_IDX)
        wally_map_keypath_add(m, khard.pub_key, 33, t_fp, 4, p10h, 5);
    else
        wally_map_keypath_add(m, k10->pub_key, 33, t_fp, 4, p10, 5);
    wally_psbt_set_output_keypaths(p, 1, m);
    wally_map_free(m);

    if (mut & MUT_SIGHASH)
        wally_psbt_set_input_sighash(p, 0, WALLY_SIGHASH_SINGLE);
    if (mut & MUT_UNKNOWN) {
        struct wally_map *u = NULL;
        const uint8_t k[3] = {0xFC, 0x01, 0x02}, v[1] = {0x01};
        wally_map_init_alloc(1, NULL, &u);
        wally_map_add(u, k, 3, v, 1);
        wally_psbt_set_input_unknowns(p, 0, u);
        wally_map_free(u);
    }

    size_t wr = 0;
    wally_psbt_to_bytes(p, 0, out, outsz, &wr);
    wally_psbt_free(p);
    wally_tx_free(tx);
    return wr;
}

// ---- script-type fixtures (legacy BIP44 / nested BIP49 / native BIP84) ----
static void derive5(uint32_t purpose, uint32_t chg, uint32_t idx, struct ext_key *o) {
    const uint32_t p[5] = {H + purpose, H, H, chg, idx};
    bip32_key_from_parent_path(&t_master, p, 5, BIP32_FLAG_KEY_PRIVATE, o);
}

// Same, with the ACCOUNT as a parameter. derive5 pins it at 0' because every
// other fixture in this file spends one account; the mixed-account caution is
// the one claim that cannot be made from a single one.
static void derive5a(uint32_t purpose, uint32_t acct, uint32_t chg, uint32_t idx,
                     struct ext_key *o) {
    const uint32_t p[5] = {H + purpose, H, H + acct, chg, idx};
    bip32_key_from_parent_path(&t_master, p, 5, BIP32_FLAG_KEY_PRIVATE, o);
}

static void build_spk(int script, const uint8_t pub[33], uint8_t *out, size_t *len) {
    size_t w = 0;
    if (script == WSCRIPT_LEGACY) {
        wally_scriptpubkey_p2pkh_from_bytes(pub, 33, WALLY_SCRIPT_HASH160, out, 25, len);
    } else if (script == WSCRIPT_NESTED) {
        uint8_t r[22];
        wally_witness_program_from_bytes(pub, 33, WALLY_SCRIPT_HASH160, r, 22, &w);
        wally_scriptpubkey_p2sh_from_bytes(r, 22, WALLY_SCRIPT_HASH160, out, 23, len);
    } else {
        wally_witness_program_from_bytes(pub, 33, WALLY_SCRIPT_HASH160, out, 22, len);
    }
}

// A 1-in (ours) 2-out (external 60k + change 39k) PSBT for the given script
// type. The input sits at in_branch/in_index and the change at 1/chg_index --
// 0/0 and 1/0 for every ordinary case; the gap-limit tests are the only
// callers that pass anything else. prove attaches the previous transaction to
// a segwit input too (legacy always has it).
static size_t mk_typed_psbt_at(int script, uint32_t purpose, uint32_t in_branch,
                               uint32_t in_index, uint32_t chg_index, int prove,
                               uint8_t *out, size_t cap) {
    struct ext_key kin, kchg;
    derive5(purpose, in_branch, in_index, &kin);
    derive5(purpose, 1, chg_index, &kchg);
    uint8_t in_spk[25], chg_spk[25];
    size_t in_len = 0, chg_len = 0;
    build_spk(script, kin.pub_key, in_spk, &in_len);
    build_spk(script, kchg.pub_key, chg_spk, &chg_len);
    uint8_t ext_spk[22] = {0x00, 0x14};
    memset(ext_spk + 2, 0x11, 20);

    struct wally_tx *prev = NULL;
    uint8_t txid[32];
    if (script == WSCRIPT_LEGACY || prove) { // legacy needs the real prev-tx txid
        wally_tx_init_alloc(2, 0, 1, 1, &prev);
        uint8_t dt[32]; memset(dt, 0xBB, 32);
        wally_tx_add_raw_input(prev, dt, 32, 0, 0xFFFFFFFF, NULL, 0, NULL, 0);
        wally_tx_add_raw_output(prev, 100000, in_spk, in_len, 0);
        wally_tx_get_txid(prev, txid, 32);
    } else {
        memset(txid, 0xAA, 32);
    }

    struct wally_tx *tx = NULL;
    wally_tx_init_alloc(2, 0, 1, 2, &tx);
    wally_tx_add_raw_input(tx, txid, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(tx, 60000, ext_spk, 22, 0);
    wally_tx_add_raw_output(tx, 39000, chg_spk, chg_len, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, 1, 2, 1, 0, &p);
    wally_psbt_set_global_tx(p, tx);

    if (prev) {
        wally_psbt_set_input_utxo(p, 0, prev);
        wally_tx_free(prev);
    }
    if (script != WSCRIPT_LEGACY) {
        struct wally_tx_output *u = NULL;
        wally_tx_output_init_alloc(100000, in_spk, in_len, &u);
        wally_psbt_set_input_witness_utxo(p, 0, u);
        wally_tx_output_free(u);
        if (script == WSCRIPT_NESTED) {      // redeem script needed to sign p2sh-p2wpkh
            uint8_t redeem[22]; size_t w = 0;
            wally_witness_program_from_bytes(kin.pub_key, 33, WALLY_SCRIPT_HASH160,
                                             redeem, 22, &w);
            wally_psbt_set_input_redeem_script(p, 0, redeem, 22);
        }
    }

    const uint32_t pin[5] = {H + purpose, H, H, in_branch, in_index},
                   pchg[5] = {H + purpose, H, H, 1, chg_index};
    struct wally_map *m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, kin.pub_key, 33, t_fp, 4, pin, 5);
    wally_psbt_set_input_keypaths(p, 0, m);
    wally_map_free(m); m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, kchg.pub_key, 33, t_fp, 4, pchg, 5);
    wally_psbt_set_output_keypaths(p, 1, m);
    wally_map_free(m);

    size_t wr = 0;
    wally_psbt_to_bytes(p, 0, out, cap, &wr);
    wally_psbt_free(p);
    wally_tx_free(tx);
    wally_bzero(&kin, sizeof kin);
    wally_bzero(&kchg, sizeof kchg);
    return wr;
}

static size_t mk_typed_psbt(int script, uint32_t purpose, uint32_t chg_index,
                            uint8_t *out, size_t cap) {
    return mk_typed_psbt_at(script, purpose, 0, 0, chg_index, 0, out, cap);
}

// Native-segwit 1-in PSBT with explicit values: input `in_val` (ours, 84h/0/0),
// one external output `ext_val`, and optionally a change output `chg_val`
// (84h/1/0). Fee is the remainder. For the dust/privacy warning tests.
static size_t mk_val_psbt(uint64_t in_val, uint64_t ext_val, uint64_t chg_val,
                          int with_change, uint8_t *out, size_t cap) {
    struct ext_key kin, kchg;
    derive5(84, 0, 0, &kin);
    derive5(84, 1, 0, &kchg);
    uint8_t in_spk[22], chg_spk[22]; size_t in_len = 0, chg_len = 0;
    build_spk(WSCRIPT_NATIVE, kin.pub_key, in_spk, &in_len);
    build_spk(WSCRIPT_NATIVE, kchg.pub_key, chg_spk, &chg_len);
    uint8_t ext_spk[22] = {0x00, 0x14};
    memset(ext_spk + 2, 0x11, 20);

    uint8_t txid[32]; memset(txid, 0xAA, 32);
    int nout = with_change ? 2 : 1;
    struct wally_tx *tx = NULL;
    wally_tx_init_alloc(2, 0, 1, nout, &tx);
    wally_tx_add_raw_input(tx, txid, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(tx, ext_val, ext_spk, 22, 0);
    if (with_change)
        wally_tx_add_raw_output(tx, chg_val, chg_spk, chg_len, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, 1, nout, 1, 0, &p);
    wally_psbt_set_global_tx(p, tx);
    struct wally_tx_output *u = NULL;
    wally_tx_output_init_alloc(in_val, in_spk, in_len, &u);
    wally_psbt_set_input_witness_utxo(p, 0, u);
    wally_tx_output_free(u);

    const uint32_t pin[5] = {H + 84, H, H, 0, 0}, pchg[5] = {H + 84, H, H, 1, 0};
    struct wally_map *m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, kin.pub_key, 33, t_fp, 4, pin, 5);
    wally_psbt_set_input_keypaths(p, 0, m);
    wally_map_free(m); m = NULL;
    if (with_change) {
        wally_map_keypath_public_key_init_alloc(1, &m);
        wally_map_keypath_add(m, kchg.pub_key, 33, t_fp, 4, pchg, 5);
        wally_psbt_set_output_keypaths(p, 1, m);
        wally_map_free(m);
    }

    size_t wr = 0;
    wally_psbt_to_bytes(p, 0, out, cap, &wr);
    wally_psbt_free(p);
    wally_tx_free(tx);
    wally_bzero(&kin, sizeof kin);
    wally_bzero(&kchg, sizeof kchg);
    return wr;
}

// n-in native-segwit PSBT, every input ours (84h/0/i) and worth `per` sats, one
// external output taking the lot minus `fee`. No change: this is the shape a
// consolidation or a wallet sweep actually has, which is what the merge caution
// is about. Each input gets its own outpoint so they are distinct.
//
// `mode` decides what backs each input's amount. That is the axis
// WPSBT_C_UNPROVEN_IN turns on, and it is a parameter rather than four builders
// so every case below spends the same coins in the same transaction:
//
//   NIN_CLAIM  witness_utxo only, invented outpoint    -> amount claimed
//   NIN_PROVE  witness_utxo + the real previous tx     -> amount proven
//   NIN_OMIT   same outpoint as PROVE, prev tx dropped -> byte-identical tx to
//              PROVE with the proof removed, which is what makes the
//              signature-unchanged regression mean anything
//   NIN_LIE    real previous tx, witness_utxo overstating it by one sat
//   NIN_LIE_LOW  the same, understating it by one sat
//
// NIN_REUSE is off that axis: proven amounts, like PROVE, but every input on
// address 84h/0/0 instead of one address each. Distinct outpoints, one
// scriptPubKey -- the shape of a wallet that has been handing out the same
// address, where joining the coins reveals nothing the chain did not have.
#define NIN_MAX 16
enum { NIN_CLAIM = 0, NIN_PROVE, NIN_OMIT, NIN_LIE, NIN_REUSE, NIN_LIE_LOW };
static size_t mk_nin_psbt_ex(int n_in, uint64_t per, uint64_t fee, int mode,
                             uint8_t *out, size_t cap) {
    uint8_t ext_spk[22] = {0x00, 0x14};
    memset(ext_spk + 2, 0x11, 20);
    if (n_in > NIN_MAX) return 0;

    // build every previous tx first: every mode but CLAIM makes the outer tx
    // spend THEIR txids, which is the whole point -- a lie about the amount
    // would change the txid and stop being a lie about this coin
    struct wally_tx *prev[NIN_MAX] = {0};
    uint8_t spks[NIN_MAX][22]; size_t spklen[NIN_MAX];
    uint8_t txids[NIN_MAX][32];
    // Which address each input sits on. REUSE pins every one of them to the
    // same child, which is what makes the count of ADDRESSES differ from the
    // count of coins.
    #define NIN_IDX(i_) ((uint32_t)(mode == NIN_REUSE ? 0 : (i_)))
    for (int i = 0; i < n_in; i++) {
        struct ext_key kin;
        derive5(84, 0, NIN_IDX(i), &kin);
        spklen[i] = 0;
        build_spk(WSCRIPT_NATIVE, kin.pub_key, spks[i], &spklen[i]);
        wally_bzero(&kin, sizeof kin);
        if (mode != NIN_CLAIM) {
            uint8_t dt[32]; memset(dt, 0xB0 + i, 32);
            wally_tx_init_alloc(2, 0, 1, 1, &prev[i]);
            wally_tx_add_raw_input(prev[i], dt, 32, 0, 0xFFFFFFFF, NULL, 0, NULL, 0);
            wally_tx_add_raw_output(prev[i], per, spks[i], spklen[i], 0);
            wally_tx_get_txid(prev[i], txids[i], 32);
        } else {
            memset(txids[i], 0xA0 + i, 32);
        }
    }

    struct wally_tx *tx = NULL;
    wally_tx_init_alloc(2, 0, n_in, 1, &tx);
    for (int i = 0; i < n_in; i++)
        wally_tx_add_raw_input(tx, txids[i], 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(tx, per * (uint64_t)n_in - fee, ext_spk, 22, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, n_in, 1, 1, 0, &p);
    wally_psbt_set_global_tx(p, tx);
    for (int i = 0; i < n_in; i++) {
        struct ext_key kin;
        derive5(84, 0, NIN_IDX(i), &kin);
        struct wally_tx_output *u = NULL;
        wally_tx_output_init_alloc(mode == NIN_LIE ? per + 1
                                   : mode == NIN_LIE_LOW ? per - 1 : per,
                                   spks[i], spklen[i], &u);
        wally_psbt_set_input_witness_utxo(p, i, u);
        wally_tx_output_free(u);
        if (mode == NIN_PROVE || mode == NIN_LIE || mode == NIN_LIE_LOW ||
            mode == NIN_REUSE)
            wally_psbt_set_input_utxo(p, i, prev[i]);
        if (prev[i]) wally_tx_free(prev[i]);

        const uint32_t pin[5] = {H + 84, H, H, 0, NIN_IDX(i)};
        struct wally_map *m = NULL;
        wally_map_keypath_public_key_init_alloc(1, &m);
        wally_map_keypath_add(m, kin.pub_key, 33, t_fp, 4, pin, 5);
        wally_psbt_set_input_keypaths(p, i, m);
        wally_map_free(m);
        wally_bzero(&kin, sizeof kin);
    }

    size_t wr = 0;
    wally_psbt_to_bytes(p, 0, out, cap, &wr);
    wally_psbt_free(p);
    wally_tx_free(tx);
    #undef NIN_IDX
    // libwally reports the length it WANTED when the buffer is short, and out
    // then holds nothing. Say so rather than handing back a phantom length.
    return wr > cap ? 0 : wr;
}

// The merge tests are about how many coins are tied together, not about who
// proved what, so they spend PROVEN coins and keep asserting the merge flag
// alone. The unproven cases below call mk_nin_psbt_ex directly.
static size_t mk_nin_psbt(int n_in, uint64_t per, uint64_t fee,
                          uint8_t *out, size_t cap) {
    return mk_nin_psbt_ex(n_in, per, fee, NIN_PROVE, out, cap);
}

// 2-in (native 84h + legacy 44h, both ours) / 2-out mixed-type PSBT: input0
// carries a witness_utxo, input1 a full prev tx. 100k + 100k in, 60k out +
// 139k change (native), fee 1000.
static size_t mk_mixed_psbt(uint8_t *out, size_t cap) {
    struct ext_key kn, kl, kchg;
    derive5(84, 0, 0, &kn);
    derive5(44, 0, 0, &kl);
    derive5(84, 1, 0, &kchg);
    uint8_t n_spk[25], l_spk[25], chg_spk[25];
    size_t n_len = 0, l_len = 0, chg_len = 0;
    build_spk(WSCRIPT_NATIVE, kn.pub_key, n_spk, &n_len);
    build_spk(WSCRIPT_LEGACY, kl.pub_key, l_spk, &l_len);
    build_spk(WSCRIPT_NATIVE, kchg.pub_key, chg_spk, &chg_len);
    uint8_t ext_spk[22] = {0x00, 0x14};
    memset(ext_spk + 2, 0x11, 20);

    struct wally_tx *prev = NULL;            // legacy input's full previous tx
    uint8_t ptxid[32], ntxid[32];
    wally_tx_init_alloc(2, 0, 1, 1, &prev);
    uint8_t dt[32]; memset(dt, 0xBB, 32);
    wally_tx_add_raw_input(prev, dt, 32, 0, 0xFFFFFFFF, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(prev, 100000, l_spk, l_len, 0);
    wally_tx_get_txid(prev, ptxid, 32);
    memset(ntxid, 0xAA, 32);

    struct wally_tx *tx = NULL;
    wally_tx_init_alloc(2, 0, 2, 2, &tx);
    wally_tx_add_raw_input(tx, ntxid, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
    wally_tx_add_raw_input(tx, ptxid, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(tx, 60000, ext_spk, 22, 0);
    wally_tx_add_raw_output(tx, 139000, chg_spk, chg_len, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, 2, 2, 1, 0, &p);
    wally_psbt_set_global_tx(p, tx);

    struct wally_tx_output *u = NULL;        // input0: native, witness_utxo
    wally_tx_output_init_alloc(100000, n_spk, n_len, &u);
    wally_psbt_set_input_witness_utxo(p, 0, u);
    wally_tx_output_free(u);
    wally_psbt_set_input_utxo(p, 1, prev);   // input1: legacy, full prev tx
    wally_tx_free(prev);

    const uint32_t pn[5] = {H + 84, H, H, 0, 0}, plg[5] = {H + 44, H, H, 0, 0},
                   pc[5] = {H + 84, H, H, 1, 0};
    struct wally_map *m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, kn.pub_key, 33, t_fp, 4, pn, 5);
    wally_psbt_set_input_keypaths(p, 0, m);
    wally_map_free(m); m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, kl.pub_key, 33, t_fp, 4, plg, 5);
    wally_psbt_set_input_keypaths(p, 1, m);
    wally_map_free(m); m = NULL;
    wally_map_keypath_public_key_init_alloc(1, &m);
    wally_map_keypath_add(m, kchg.pub_key, 33, t_fp, 4, pc, 5);
    wally_psbt_set_output_keypaths(p, 1, m);
    wally_map_free(m);

    size_t wr = 0;
    wally_psbt_to_bytes(p, 0, out, cap, &wr);
    wally_psbt_free(p);
    wally_tx_free(tx);
    wally_bzero(&kn, sizeof kn);
    wally_bzero(&kl, sizeof kl);
    wally_bzero(&kchg, sizeof kchg);
    return wr;
}

// 2-in / 1-out native-segwit PSBT with the ACCOUNT of each input as a
// parameter: input0 at m/84h/0h/<a0>h/0/0, input1 at m/84h/0h/<a1>h/0/0. Both
// carry their full previous transaction, so the amounts are proven and two
// distinct addresses is well under the merge bar -- whatever this fixture
// reports is about the accounts and nothing else.
//
// `locktime` and `seq` are the other axis: a locktime BINDS only when an input
// leaves its sequence short of 0xFFFFFFFF, and a fixture that could not set
// both independently could not tell the two apart.
static size_t mk_acct_psbt(uint32_t a0, uint32_t a1, uint32_t locktime,
                           uint32_t seq, uint8_t *out, size_t cap) {
    struct ext_key k0, k1;
    derive5a(84, a0, 0, 0, &k0);
    derive5a(84, a1, 0, 0, &k1);
    uint8_t spk0[25], spk1[25];
    size_t l0 = 0, l1 = 0;
    build_spk(WSCRIPT_NATIVE, k0.pub_key, spk0, &l0);
    build_spk(WSCRIPT_NATIVE, k1.pub_key, spk1, &l1);
    uint8_t ext_spk[22] = {0x00, 0x14};
    memset(ext_spk + 2, 0x11, 20);

    struct wally_tx *prev[2] = {0};
    uint8_t txid[2][32];
    const uint8_t *spk[2] = {spk0, spk1};
    const size_t   slen[2] = {l0, l1};
    for (int i = 0; i < 2; i++) {
        uint8_t dt[32]; memset(dt, 0xC0 + i, 32);
        wally_tx_init_alloc(2, 0, 1, 1, &prev[i]);
        wally_tx_add_raw_input(prev[i], dt, 32, 0, 0xFFFFFFFF, NULL, 0, NULL, 0);
        wally_tx_add_raw_output(prev[i], 100000, spk[i], slen[i], 0);
        wally_tx_get_txid(prev[i], txid[i], 32);
    }

    struct wally_tx *tx = NULL;
    wally_tx_init_alloc(2, locktime, 2, 1, &tx);
    for (int i = 0; i < 2; i++)
        wally_tx_add_raw_input(tx, txid[i], 32, 0, seq, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(tx, 199000, ext_spk, 22, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, 2, 1, 1, 0, &p);
    wally_psbt_set_global_tx(p, tx);
    const uint32_t path[2][5] = {{H + 84, H, H + a0, 0, 0},
                                 {H + 84, H, H + a1, 0, 0}};
    const struct ext_key *k[2] = {&k0, &k1};
    for (int i = 0; i < 2; i++) {
        wally_psbt_set_input_utxo(p, (size_t)i, prev[i]);
        struct wally_map *m = NULL;
        wally_map_keypath_public_key_init_alloc(1, &m);
        wally_map_keypath_add(m, k[i]->pub_key, 33, t_fp, 4, path[i], 5);
        wally_psbt_set_input_keypaths(p, (size_t)i, m);
        wally_map_free(m);
    }

    size_t wr = 0;
    wally_psbt_to_bytes(p, 0, out, cap, &wr);
    wally_psbt_free(p);
    wally_tx_free(tx);
    for (int i = 0; i < 2; i++) wally_tx_free(prev[i]);
    wally_bzero(&k0, sizeof k0);
    wally_bzero(&k1, sizeof k1);
    return wr;
}

static void test_one_script(int script, uint32_t purpose, const char *label,
                            const char *prefix, const char *wrapper,
                            const char *bwpre) {
    char nm[64], addr[92];
    kiss_set_network(0);
    kiss_set_script(script);
    snprintf(nm, sizeof nm, "%s script reads back", label);
    chki(nm, kiss_script(), script);

    // receive address: right prefix AND equal to an independent derivation
    snprintf(nm, sizeof nm, "%s addr rc", label);
    chki(nm, kiss_session_address(0, 0, addr, sizeof addr), 0);
    snprintf(nm, sizeof nm, "%s addr prefix %s", label, prefix);
    chkb(nm, strncmp(addr, prefix, strlen(prefix)) == 0);
    {
        struct ext_key k; derive5(purpose, 0, 0, &k);
        char *ia = NULL;
        int ok;
        if (script == WSCRIPT_NATIVE) ok = wally_bip32_key_to_addr_segwit(&k, "bc", 0, &ia) == WALLY_OK;
        else ok = wally_bip32_key_to_address(&k,
                     script == WSCRIPT_LEGACY ? WALLY_ADDRESS_TYPE_P2PKH : WALLY_ADDRESS_TYPE_P2SH_P2WPKH,
                     script == WSCRIPT_LEGACY ? 0x00 : 0x05, &ia) == WALLY_OK;
        snprintf(nm, sizeof nm, "%s addr matches independent derive", label);
        chkb(nm, ok && ia && strcmp(addr, ia) == 0);
        if (ia) wally_free_string(ia);
    }

    // descriptor: right wrapper + purpose
    {
        char desc[256];
        chki("descriptor rc", kiss_session_descriptor(desc, sizeof desc), 0);
        snprintf(nm, sizeof nm, "%s descriptor wrapper", label);
        chkb(nm, strncmp(desc, wrapper, strlen(wrapper)) == 0);
        char want[16]; snprintf(want, sizeof want, "/%uh/0h/0h]", purpose);
        snprintf(nm, sizeof nm, "%s descriptor purpose", label);
        chkb(nm, strstr(desc, want) != NULL);
    }

    // BlueWallet export: "[fp/purpose'/0'/0']" origin + the SLIP-132 prefix
    // BlueWallet wants (zpub/ypub, plain xpub for legacy)
    {
        char bw[192], worig[24];
        snprintf(nm, sizeof nm, "%s bw export rc", label);
        chki(nm, kiss_session_bw_export(bw, sizeof bw), 0);
        snprintf(worig, sizeof worig, "[73c5da0a/%u'/0'/0']", purpose);
        snprintf(nm, sizeof nm, "%s bw export origin", label);
        chkb(nm, strncmp(bw, worig, strlen(worig)) == 0);
        snprintf(nm, sizeof nm, "%s bw export prefix %s", label, bwpre);
        chkb(nm, strncmp(bw + strlen(worig), bwpre, strlen(bwpre)) == 0);
    }

    // sign roundtrip
    {
        uint8_t pb[4096], sb[4096]; size_t sw = 0;
        wpsbt_summary_t sum;
        size_t pl = mk_typed_psbt(script, purpose, 0, pb, sizeof pb);
        snprintf(nm, sizeof nm, "%s psbt load rc", label);
        chki(nm, kiss_psbt_load(pb, pl, &sum), 0);
        snprintf(nm, sizeof nm, "%s psbt READY", label);
        chki(nm, sum.status, WPSBT_READY);
        snprintf(nm, sizeof nm, "%s change re-derived", label);
        chkb(nm, sum.outs[1].is_change);
        snprintf(nm, sizeof nm, "%s in/send/change", label);
        chkb(nm, sum.in_sats == 100000 && sum.send_sats == 60000 &&
                 sum.change_sats == 39000 && sum.fee_sats == 1000);
        snprintf(nm, sizeof nm, "%s sign rc", label);
        chki(nm, kiss_psbt_sign(sb, sizeof sb, &sw), 0);
        struct wally_psbt *sp = NULL;
        snprintf(nm, sizeof nm, "%s signed parses", label);
        chkb(nm, wally_psbt_from_bytes(sb, sw, 0, &sp) == WALLY_OK);
        if (sp) {
            // Golden vector: the input-0 signature must equal the byte string an
            // INDEPENDENT signer (embit, tools/sign_fixtures/gen_sign_vectors.py)
            // produced for the same PSBT + dev seed. A change to nonce derivation
            // or low-R grinding fails here. This is the Dark Skippy tell caught
            // at the source: the nonce is not free, and CI proves it did not move.
            const char *want = strcmp(label, "legacy") == 0 ? SV_ECDSA_LEGACY
                             : strcmp(label, "nested") == 0 ? SV_ECDSA_NESTED
                             : SV_ECDSA_NATIVE;
            char got[160] = {0};
            if (sp->inputs[0].signatures.num_items == 1) {
                const struct wally_map_item *it = &sp->inputs[0].signatures.items[0];
                char *gh = NULL;
                wally_hex_from_bytes(it->value, it->value_len, &gh);
                if (gh) { snprintf(got, sizeof got, "%s", gh); wally_free_string(gh); }
            }
            snprintf(nm, sizeof nm, "%s signature is the golden byte string", label);
            chk(nm, got, want);
            snprintf(nm, sizeof nm, "%s signed finalizes", label);
            chkb(nm, wally_psbt_finalize(sp, 0) == WALLY_OK);
            struct wally_tx *stx = NULL;
            snprintf(nm, sizeof nm, "%s signed extracts", label);
            chkb(nm, wally_psbt_extract(sp, 0, &stx) == WALLY_OK);
            if (stx) wally_tx_free(stx);
            wally_psbt_free(sp);
        }
        kiss_psbt_free();
        if (strcmp(label, "native") == 0) {
            // Signature fingerprint: sha256 of the input's signature bytes, first
            // 4 bytes. Computed independently from SV_ECDSA_NATIVE:
            //   python3 -c "import hashlib;print(hashlib.sha256(bytes.fromhex('<native sig>')).hexdigest()[:8])"
            char fp[9] = {0};
            chki("sig fingerprint rc", kiss_psbt_sig_fingerprint(sb, sw, fp), 0);
            chk("sig fingerprint is the golden code", fp, "a1e0d4c5");

            // Determinism localizer: the same PSBT signs to the same bytes every
            // time. A stray RNG in the nonce path breaks this even where a golden
            // vector might still match by luck. Reload, re-sign, require identical
            // bytes AND an identical fingerprint.
            wpsbt_summary_t s2; uint8_t sb2[4096]; size_t sw2 = 0;
            kiss_psbt_load(pb, pl, &s2);
            chki("native re-sign rc", kiss_psbt_sign(sb2, sizeof sb2, &sw2), 0);
            chkb("native signing is deterministic (byte-identical)",
                 sw2 == sw && memcmp(sb2, sb, sw) == 0);
            char fp2[9] = {0};
            kiss_psbt_sig_fingerprint(sb2, sw2, fp2);
            chkb("sig fingerprint stable across re-sign", strcmp(fp, fp2) == 0);
            kiss_psbt_free();
        }
    }
    kiss_set_script(WSCRIPT_NATIVE);
}

// The boot signing selftest (kiss_sign_selftest) reproduces two golden
// signatures with the frozen rules. Here we check that it passes AND that the
// vectors it pins actually discriminate: a golden vector a weaker rule also
// satisfies would sit in the binary proving nothing.
static void test_bip461(void) {
    uint8_t key[32], msg[32], sig[64], expected[64], pub[33], der[72];
    size_t written;
    for (size_t i = 0; i < sizeof bip461_vectors / sizeof bip461_vectors[0]; ++i) {
        chki("BIP461 decode key", wally_hex_to_bytes(bip461_vectors[i].key, key, 32, &written), WALLY_OK);
        chki("BIP461 decode hash", wally_hex_to_bytes(bip461_vectors[i].msg, msg, 32, &written), WALLY_OK);
        chki("BIP461 decode signature", wally_hex_to_bytes(bip461_vectors[i].sig, expected, 64, &written), WALLY_OK);
        chki("BIP461 sign", wally_ec_sig_from_bytes(key, 32, msg, 32,
             EC_FLAG_ECDSA | EC_FLAG_GRIND_R, sig, 64), WALLY_OK);
        chkb("BIP461 independent exact bytes", memcmp(sig, expected, 64) == 0);
        chkb("BIP461 low R", sig[0] < 0x80);
        chki("BIP461 public key", wally_ec_public_key_from_private_key(key, 32, pub, 33), WALLY_OK);
        chki("BIP461 verifies (including low S)", wally_ec_sig_verify(pub, 33, msg, 32,
             EC_FLAG_ECDSA, sig, 64), WALLY_OK);
        chki("BIP461 DER", wally_ec_sig_to_der(sig, 64, der, sizeof der, &written), WALLY_OK);
        chkb("BIP461 DER at most 70 bytes", written <= 70);
    }
    memset(key, 0, sizeof key);
    chkb("BIP461 rejects zero key", wally_ec_sig_from_bytes(key, 32, msg, 32,
         EC_FLAG_ECDSA | EC_FLAG_GRIND_R, sig, 64) != WALLY_OK);
    wally_hex_to_bytes("fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141", key, 32, &written);
    chkb("BIP461 rejects curve order key", wally_ec_sig_from_bytes(key, 32, msg, 32,
         EC_FLAG_ECDSA | EC_FLAG_GRIND_R, sig, 64) != WALLY_OK);
}

static void test_boot_sign_selftest(void) {
    chki("boot sign selftest rc", kiss_sign_selftest(), 0);

    uint8_t sig[64];
    // Discrimination 1: drop the low-R grinding. BSV_MSG was chosen so the
    // counter-0 RFC6979 nonce gives a high R, so plain ECDSA must differ.
    chkb("ECDSA vector is unreachable without grind-R",
         wally_ec_sig_from_bytes(BSV_KEY, 32, BSV_MSG, 32,
                                 EC_FLAG_ECDSA, sig, sizeof sig) == WALLY_OK &&
         memcmp(sig, BSV_ECDSA, sizeof sig) != 0);

    // Discrimination 2: the vector is the zero-aux one, so ANY caller-supplied
    // aux must miss it. That is the direction worth pinning now -- the rule is
    // standard BIP340, and this is what fires if an aux is ever fed back in.
    uint8_t some_aux[32];
    memset(some_aux, 0x33, sizeof some_aux);
    chkb("Schnorr vector is unreachable with a caller-supplied aux",
         wally_ec_sig_from_bytes_aux(BSV_KEY, 32, BSV_MSG, 32,
                                     some_aux, sizeof some_aux,
                                     EC_FLAG_SCHNORR, sig, sizeof sig) == WALLY_OK &&
         memcmp(sig, BSV_SCHNORR, sizeof sig) != 0);

    // And the same signature reached the standard way: an explicit all-zero aux
    // and no aux at all are the same rule, which is why sp_schnorr_sign can
    // drop the parameter without changing a byte.
    uint8_t zero_aux[32] = {0};
    chkb("zero aux and no aux are the same BIP340 signature",
         wally_ec_sig_from_bytes_aux(BSV_KEY, 32, BSV_MSG, 32,
                                     zero_aux, sizeof zero_aux,
                                     EC_FLAG_SCHNORR, sig, sizeof sig) == WALLY_OK &&
         memcmp(sig, BSV_SCHNORR, sizeof sig) == 0);
}

// Blinding. secp256k1 multiplies the secret by a random scalar and divides it
// back out, so the power and timing traces of a signature stop being a
// function of the key alone. It costs one call and neither context had ever
// had it: libwally's global, and the separate one kiss_sp builds for BIP340.
//
// The whole risk of turning it on is that a signature stops being reproducible,
// which on this device would be a worse bug than the one being fixed -- so the
// test is not "does randomize return 0", it is "sign the same thing either side
// of a re-randomize and get the same bytes". Both signing paths, because they
// hold different contexts.
static void test_secp_randomize(void) {
    chki("secp randomize rc", kiss_secp_randomize(), 0);
    chki("secp randomize again rc", kiss_secp_randomize(), 0);

    // libwally's context: the boot selftest re-signs golden ECDSA + BIP340
    chki("boot sign selftest survives randomize", kiss_sign_selftest(), 0);

    // kiss_sp's context: BIP340 over a fixed key and message
    uint8_t d[32], msg[32], sig1[64], sig2[64];
    memset(d, 0x11, sizeof d);
    memset(msg, 0x22, sizeof msg);
    int ok1 = sp_schnorr_sign(d, msg, sig1) == 0;
    chki("secp randomize between signings", kiss_secp_randomize(), 0);
    int ok2 = sp_schnorr_sign(d, msg, sig2) == 0;
    chkb("schnorr is identical either side of a randomize",
         ok1 && ok2 && memcmp(sig1, sig2, sizeof sig1) == 0);
}

// ---- card mode: the same wallet with its keys on a Satochip ----
// The emulated card holds the dev seed, so every public answer must equal the
// seed session's, and every signature it makes must verify against a sighash
// computed here independently, with libwally's transaction API rather than
// the PSBT one the signer used.
static int card_sigs_verify(const uint8_t *signed_psbt, size_t len)
{
    struct wally_psbt *p = NULL;
    struct wally_tx *tx = NULL;
    int ok = wally_psbt_from_bytes(signed_psbt, len, 0, &p) == WALLY_OK &&
             wally_psbt_extract(p, WALLY_PSBT_EXTRACT_NON_FINAL, &tx) == WALLY_OK;
    for (size_t i = 0; ok && i < p->num_inputs; i++) {
        const struct wally_psbt_input *in = &p->inputs[i];
        if (in->signatures.num_items != 1) { ok = 0; break; }
        const struct wally_map_item *it = &in->signatures.items[0];
        uint8_t sc[25], h[32], sig[64], norm[64];
        size_t scl = 0;
        uint64_t amount;
        uint32_t flags = 0;
        if (in->witness_utxo) {                     // BIP143 with the p2pkh scriptCode
            amount = in->witness_utxo->satoshi;
            wally_scriptpubkey_p2pkh_from_bytes(it->key, 33, WALLY_SCRIPT_HASH160,
                                                sc, sizeof sc, &scl);
            flags = WALLY_TX_FLAG_USE_WITNESS;
        } else {                                    // legacy: the prevout script
            const struct wally_tx_output *o = &in->utxo->outputs[tx->inputs[i].index];
            amount = o->satoshi;
            memcpy(sc, o->script, o->script_len);
            scl = o->script_len;
        }
        ok = it->value[it->value_len - 1] == WALLY_SIGHASH_ALL &&
             wally_tx_get_btc_signature_hash(tx, i, sc, scl, amount, WALLY_SIGHASH_ALL,
                                             flags, h, sizeof h) == WALLY_OK &&
             wally_ec_sig_from_der(it->value, it->value_len - 1, sig, sizeof sig) == WALLY_OK &&
             wally_ec_sig_verify(it->key, 33, h, 32, EC_FLAG_ECDSA, sig, 64) == WALLY_OK &&
             wally_ec_sig_normalize(sig, 64, norm, 64) == WALLY_OK &&
             memcmp(sig, norm, 64) == 0;           // low S
    }
    wally_tx_free(tx);
    wally_psbt_free(p);
    return ok;
}

static void test_card_signing(void)
{
    static uint8_t pb[4096], out[QRT_MAX_SIGNED_PSBT];
    char a[128], b[256], seed_desc[2][256], seed_bw[2][256], seed_addr[2][3][128];
    wpsbt_summary_t sum;
    size_t sw = 0;
    uint8_t fp[4];
    static const int scripts[3] = { WSCRIPT_NATIVE, WSCRIPT_NESTED, WSCRIPT_LEGACY };

    // the seed session's public answers, on both networks and all three types
    chki("card: seed session opens", kiss_session_open(NULL), 0);
    for (int net = 0; net < 2; net++) {
        kiss_set_network(net);
        for (int t = 0; t < 3; t++) {
            kiss_set_script(scripts[t]);
            kiss_session_address(1, 7, seed_addr[net][t], sizeof seed_addr[net][t]);
        }
        kiss_set_script(WSCRIPT_NATIVE);
        kiss_session_descriptor(seed_desc[net], sizeof seed_desc[net]);
        kiss_session_bw_export(seed_bw[net], sizeof seed_bw[net]);
    }
    kiss_set_network(0);
    kiss_session_close();

    chki("card: emulated Satochip session opens", test_satocard_open_session(), 0);
    chkb("card: session says card", kiss_session_card());
    chkb("card: no master key in RAM", kiss_session_master() == NULL);
    chkb("card: fingerprint is the seed's",
         kiss_session_fingerprint(fp) == 0 && memcmp(fp, t_fp, 4) == 0);
    int same = 1;
    for (int net = 0; net < 2; net++) {
        kiss_set_network(net);
        for (int t = 0; t < 3; t++) {
            kiss_set_script(scripts[t]);
            if (kiss_session_address(1, 7, a, sizeof a) != 0 || strcmp(a, seed_addr[net][t]) != 0)
                same = 0;
        }
        kiss_set_script(WSCRIPT_NATIVE);
        if (kiss_session_descriptor(b, sizeof b) != 0 || strcmp(b, seed_desc[net]) != 0)
            same = 0;
        if (kiss_session_bw_export(b, sizeof b) != 0 || strcmp(b, seed_bw[net]) != 0)
            same = 0;
    }
    kiss_set_network(0);
    chkb("card: addresses, descriptors and exports match the seed's", same);
    chkb("card: no silent-payment address", kiss_session_sp_address(a, sizeof a) != 0);
    chkb("card: no scan key export", kiss_session_sp_scan_export(b, sizeof b) != 0);

    // every script type signs on the card and verifies independently
    static const uint32_t purposes[3] = { 84, 49, 44 };
    for (int t = 0; t < 3; t++) {
        char nm[64];
        size_t pl = mk_typed_psbt(scripts[t], purposes[t], 0, pb, sizeof pb);
        snprintf(nm, sizeof nm, "card: %u psbt loads READY", (unsigned)purposes[t]);
        chkb(nm, kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_READY);
        snprintf(nm, sizeof nm, "card: %u psbt signs", (unsigned)purposes[t]);
        chki(nm, kiss_psbt_sign(out, sizeof out, &sw), 0);
        snprintf(nm, sizeof nm, "card: %u signature verifies, low S", (unsigned)purposes[t]);
        chkb(nm, card_sigs_verify(out, sw));
        // the QR copy carries the card's signatures and what checks them
        static uint8_t qr[QRT_MAX_SIGNED_PSBT];
        size_t ql = 0;
        snprintf(nm, sizeof nm, "card: %u QR copy is smaller and still verifies",
                 (unsigned)purposes[t]);
        chkb(nm, kiss_psbt_export_copy(out, sw, qr, sizeof qr, &ql) == 0 &&
                 ql < sw && card_sigs_verify(qr, ql));
        kiss_psbt_free();
    }
    size_t pl = mk_nin_psbt(2, 100000, 2000, pb, sizeof pb);
    chkb("card: 2-input psbt loads", kiss_psbt_load(pb, pl, &sum) == 0 && sum.status != WPSBT_STOP);
    chki("card: 2-input psbt signs", kiss_psbt_sign(out, sizeof out, &sw), 0);
    chkb("card: both inputs verify", card_sigs_verify(out, sw));
    kiss_psbt_free();

    // Bytes already filed under the input key. The card's add is ignored
    // exactly like libwally's, so before the sign path cleared them this
    // returned success carrying the junk instead of the card's signature.
    {
        static const uint8_t junk[9] = {0x30, 0x06, 0x02, 0x01, 0x01, 0x02, 0x01, 0x01, 0x01};
        struct wally_psbt *p = NULL;
        pl = mk_typed_psbt(WSCRIPT_NATIVE, 84, 0, pb, sizeof pb);
        if (wally_psbt_from_bytes(pb, pl, 0, &p) == WALLY_OK) {
            const struct wally_map_item *k = &p->inputs[0].keypaths.items[0];
            wally_psbt_add_input_signature(p, 0, k->key, k->key_len, junk, sizeof junk);
            wally_psbt_to_bytes(p, 0, pb, sizeof pb, &pl);
            wally_psbt_free(p);
        }
        chkb("card: presigned psbt loads READY",
             kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_READY);
        int rc = kiss_psbt_sign(out, sizeof out, &sw);
        chkb("card: presigned psbt gets the card's own signature",
             rc == 0 && card_sigs_verify(out, sw));
        kiss_psbt_free();
    }

    // a foreign change output is still caught with public keys only
    pl = mk_psbt(MUT_FAKE_CHG, pb, sizeof pb);
    chkb("card: fake change still caught",
         kiss_psbt_load(pb, pl, &sum) == 0 && sum.status != WPSBT_READY);
    kiss_psbt_free();

    pl = mk_typed_psbt(WSCRIPT_NATIVE, 84, 0, pb, sizeof pb);
    kiss_psbt_load(pb, pl, &sum);
    test_satocard_fault(1);
    chki("card: card pulled mid-sign", kiss_psbt_sign(out, sizeof out, &sw), -9);
    test_satocard_fault(2);
    chki("card: a signature by another key is refused", kiss_psbt_sign(out, sizeof out, &sw), -10);
    test_satocard_fault(0);
    kiss_psbt_free();

    kiss_session_close();
    chkb("card: lock ends the card session", !kiss_session_card() && !kiss_cardwallet_active());
    chkb("card: nothing derives after lock", kiss_session_address(0, 0, a, sizeof a) != 0);
    kiss_set_script(WSCRIPT_NATIVE);
    chki("card: seed session reopens for the rest", kiss_session_open(""), 0);
}

// Locking drops the transaction, not just the key. kiss_psbt_load returns -1
// before reaching its own free() when there is no session, so lock-then-open
// was the sequence that kept the last PSBT parsed in RAM -- every address and
// amount in it -- until something happened to load another.
static void test_lock_drops_psbt(const uint8_t *psbt, size_t len)
{
    wpsbt_summary_t sum;
    wpsbt_details_t det;

    chki("lock: psbt loads READY first",
         kiss_psbt_load(psbt, len, &sum) == 0 && sum.status == WPSBT_READY ? 0 : 1, 0);
    chkb("lock: details are available while open", kiss_psbt_details(&det) == 0);

    chkb("lock: a transaction is held while open", kiss_psbt_held());

    kiss_session_close();
    // The readers already refused without a session, so nothing could be shown.
    // Refusing to SHOW it and not HOLDING it are different claims, and this is
    // the second one: the parsed transaction -- every address and amount in it
    // -- must not still be in RAM after the device locks.
    chkb("lock: no transaction is held after the lock", !kiss_psbt_held());
    chkb("lock: and no reader offers one", kiss_psbt_details(&det) != 0);

    // and a load attempted with no session must not resurrect the old one
    chkb("lock: a load with no session is refused",
         kiss_psbt_load(psbt, len, &sum) != 0);
    chkb("lock: the refused load resurrected nothing", !kiss_psbt_held());

    chki("lock: reopen for the rest of the suite", kiss_session_open(NULL), 0);
}

// The unlock stopped deriving the seed a second time just to learn what the
// keys are called, and reads the fingerprint off the session key instead. The
// whole claim is that those are the same four bytes; this is that claim, with
// and without a passphrase, plus the refusal that keeps a stale answer from
// being served after a lock.
static void test_session_fingerprint(void) {
    uint8_t want[4], got[4];

    chki("fp: decoy session opens", kiss_session_open(NULL), 0);
    chki("fp: derived from the seed", kiss_fingerprint(NULL, want), 0);
    chki("fp: read off the session", kiss_session_fingerprint(got), 0);
    chkb("fp: the decoy agrees with itself", memcmp(want, got, 4) == 0);

    chki("fp: passphrase session opens", kiss_session_open("kiss"), 0);
    chki("fp: derived from the seed", kiss_fingerprint("kiss", want), 0);
    chki("fp: read off the session", kiss_session_fingerprint(got), 0);
    chkb("fp: the passphrase agrees with itself", memcmp(want, got, 4) == 0);
    chkb("fp: and is not the decoy's",
         kiss_fingerprint(NULL, want) == 0 && memcmp(want, got, 4) != 0);

    kiss_session_close();
    chkb("fp: refused with no session", kiss_session_fingerprint(got) != 0);
    chki("fp: reopen for the rest of the suite", kiss_session_open(NULL), 0);
}

// A selftest whose failure changes nothing is decoration. Force it to fail and
// prove the signer refuses: the same shape as OVERLAPCHECK_SELFTEST, which
// exists because a clean sweep means nothing without proof the gate can fire.
static void test_sign_refused_when_selftest_fails(const uint8_t *psbt, size_t len) {
    wpsbt_summary_t sum;
    uint8_t out[4096];
    size_t written = 0;

    kiss_sign_selftest_force_fail(1);
    chki("selftest reports the forced failure", kiss_sign_selftest(), 99);
    chki("psbt load still works", kiss_psbt_load(psbt, len, &sum), 0);
    chkb("signing is REFUSED while the selftest fails",
         kiss_psbt_sign(out, sizeof out, &written) != 0);
    chki("nothing was written", (long long)written, 0);
    kiss_psbt_free();

    kiss_sign_selftest_force_fail(0);
    chki("selftest passes again once un-forced", kiss_sign_selftest(), 0);
    chki("psbt load works", kiss_psbt_load(psbt, len, &sum), 0);
    chki("signing works again", kiss_psbt_sign(out, sizeof out, &written), 0);
    kiss_psbt_free();
}

int main(int argc, char **argv) {
    // KISS_TEST_ONLY=cament: the camera entropy scoring alone. Before the
    // lock and the storage suites: it reads no seed and no card, so it runs
    // nothing else and counts nothing else.
    {
        const char *only = getenv("KISS_TEST_ONLY");
        if (only && strcmp(only, "cament") == 0) {
            int f = test_cament();
            printf("cament only: %d failure(s)\n", f);
            return f ? 1 : 0;
        }
    }
    // The tests own the fake card too -- test_seed_layer writes it, and a walk
    // running beside them rewrites it underneath. Same lock, same reason.
    kiss_sim_lock("kisstest");
    // step 7 first: ends with the dev seed stored, which everything below uses
    fails += test_seed_layer();
    fails += test_backup_layer();
    fails += test_sdseed_layer();
    // KISS_TEST_ONLY=storage stops here: the seed, backup and card storage
    // suites in a few seconds, for a storage change being reworked. The full
    // run is still what CI and the commit hook's full lane use.
    {
        const char *only = getenv("KISS_TEST_ONLY");
        if (only && strcmp(only, "storage") == 0) {
            printf("storage only: %d failure(s)\n", fails);
            return fails ? 1 : 0;
        }
        // KISS_TEST_ONLY=msgsign: the message signer's suite alone, on the
        // dev seed the storage suites above leave stored.
        if (only && strcmp(only, "msgsign") == 0) {
            fails += test_msgsign();
            printf("msgsign only: %d failure(s)\n", fails);
            return fails ? 1 : 0;
        }
    }
    fails += test_kef();
    fails += test_satocard();
    fails += test_ccid();
    fails += test_fido();
    fails += test_usage();
    fails += test_defrow();
    fails += test_duress();
    fails += test_gword();
    fails += test_coverword();
    fails += test_touch();
    fails += test_rehearse();
    fails += test_passedit();
    fails += test_tapent();
    fails += test_cament();
    fails += test_art();
    fails += test_dice();
    fails += test_rngq();
    fails += test_lastword();
    fails += test_cards_q();
    fails += test_fw();
    fails += test_pq();
    fails += test_ecash();
    fails += test_msgsign();

    test_boot_sign_selftest();
    test_bip461();
    test_secp_randomize();

    uint8_t fp[4] = {0};
    int rc = kiss_selftest(fp);
    printf("fingerprint: %02X%02X%02X%02X\n", fp[0], fp[1], fp[2], fp[3]);
    if (rc != 0) {
        printf("FAIL: kiss_selftest stage %d\n", rc);
        return 1;
    }
    printf("PASS: BIP39 test vector -> 73C5DA0A\n");

    // ---- entropy mixing: seed = SHA256(camera_hash || TRNG bytes), so neither
    // a predictable scene nor a weak chip RNG can weaken the seed alone ----
    {
        uint8_t a[32], b[32], c[32], m1[32], m2[32], m3[32], want[32], cat[64];
        memset(a, 0xAA, 32); memset(b, 0xBB, 32); memset(c, 0xCC, 32);
        chki("entropy mix rc", kiss_entropy_mix(a, b, m1), 0);
        memcpy(cat, a, 32); memcpy(cat + 32, b, 32);
        chkb("entropy mix is SHA256(a||b)",
             wally_sha256(cat, 64, want, 32) == WALLY_OK && memcmp(m1, want, 32) == 0);
        chkb("entropy mix != camera hash alone", memcmp(m1, a, 32) != 0);
        kiss_entropy_mix(a, c, m2);
        chkb("TRNG bytes change the result", memcmp(m1, m2, 32) != 0);
        kiss_entropy_mix(c, b, m3);
        chkb("camera bytes change the result", memcmp(m1, m3, 32) != 0);
    }

    // ---- step 4: session + BIP84 (vectors straight from the BIP84 document) ----
    // The BIP84 vectors are MAINNET addresses; the factory default is testnet
    // now (KISS_NET_DEFAULT_TESTNET), so the network is pinned rather than
    // inherited -- a vector test that depends on the product's default is a
    // test that flips when the default does.
    kiss_set_network(0);
    if (kiss_session_open(NULL) != 0) { printf("FAIL: kiss_session_open\n"); return 1; }

    char addr[91];
    if (kiss_session_address(0, 0, addr, sizeof addr) != 0) { printf("FAIL: address 0/0 rc\n"); return 1; }
    chk("m/84h/0h/0h/0/0", addr, "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu");
    if (kiss_session_address(0, 1, addr, sizeof addr) == 0)
        chk("m/84h/0h/0h/0/1", addr, "bc1qnjg0jd8228aq7egyzacy8cys3knf9xvrerkf9g");
    else { printf("FAIL: address 0/1 rc\n"); fails++; }
    if (kiss_session_address(1, 0, addr, sizeof addr) == 0)
        chk("m/84h/0h/0h/1/0", addr, "bc1q8c6fshw2dlwun7ekn9qwf37cu2rn755upcp6el");
    else { printf("FAIL: address 1/0 rc\n"); fails++; }

    // The on-device verifier distinguishes three materially different cases:
    // ours/current-network, valid but from the other network, and malformed.
    // A current-network address that simply is not ours is handled separately
    // by the UI's bounded 100-address search.
    {
        const char *tb = "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl";
        chki("mainnet address validates for mainnet",
             kiss_address_validate(
                 "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu"),
             WADDR_CURRENT_NETWORK);
        chki("testnet address is wrong while on mainnet",
             kiss_address_validate(tb), WADDR_WRONG_NETWORK);
        chki("malformed address is invalid",
             kiss_address_validate("not-an-address"), WADDR_INVALID);
        kiss_set_network(1);
        chki("testnet address validates for testnet",
             kiss_address_validate(tb), WADDR_CURRENT_NETWORK);
        chki("mainnet address is wrong while on testnet",
             kiss_address_validate(
                 "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu"),
             WADDR_WRONG_NETWORK);
        kiss_set_network(0);
    }

    // SIGNET is a LABEL. Everything a signer can compute is byte identical to
    // TESTNET -- same coin type, same hrp, same tpub, same address -- and the
    // one thing that differs is the word on the screen. This is the guard
    // against a later branch on kiss_network() in a derivation path: the
    // moment one appears, the descriptors below stop matching.
    {
        char tn_addr[128], sg_addr[128], tn_desc[256], sg_desc[256];
        kiss_set_network(KISS_NET_TESTNET);
        chki("testnet is a test network", kiss_testnet(), 1);
        chk("testnet names itself", kiss_net_name(), "TESTNET");
        int rc = kiss_session_address(0, 0, tn_addr, sizeof tn_addr);
        rc |= kiss_session_descriptor(tn_desc, sizeof tn_desc);
        kiss_set_network(KISS_NET_SIGNET);
        chki("signet is a test network too", kiss_testnet(), 1);
        chki("signet keeps its own value", kiss_network(), KISS_NET_SIGNET);
        chk("signet names itself", kiss_net_name(), "SIGNET");
        rc |= kiss_session_address(0, 0, sg_addr, sizeof sg_addr);
        rc |= kiss_session_descriptor(sg_desc, sizeof sg_desc);
        chki("signet/testnet derivation rc", rc, 0);
        chk("signet address == testnet address", sg_addr, tn_addr);
        chk("signet descriptor == testnet descriptor", sg_desc, tn_desc);
        // Out of range is the old boolean's true, not a fourth network.
        kiss_set_network(7);
        chk("an unknown network reads as TESTNET", kiss_net_name(), "TESTNET");
        kiss_set_network(0);
    }

    char desc[256];
    if (kiss_session_descriptor(desc, sizeof desc) != 0) { printf("FAIL: descriptor rc\n"); return 1; }
    printf("descriptor: %s\n", desc);
    if (strncmp(desc, "wpkh([73c5da0a/84h/0h/0h]xpub", 29) == 0 &&
        strcmp(desc + strlen(desc) - 9, "/<0;1>/*)") == 0) {
        printf("PASS: descriptor shape\n");
    } else {
        printf("FAIL: descriptor shape\n");
        fails++;
    }

    // roundtrip: the xpub inside the descriptor must re-derive the 0/0 vector address
    // (proves the exported account key is really m/84h/0h/0h of the seed)
    const char *xs = strchr(desc, ']');
    const char *xe = strstr(desc, "/<");
    if (xs && xe && xe > xs + 1) {
        char xpub[128] = {0};
        memcpy(xpub, xs + 1, (size_t)(xe - xs - 1));
        struct ext_key acct, child;
        uint32_t path[2] = {0, 0};
        char *a58 = NULL;
        if (bip32_key_from_base58(xpub, &acct) == WALLY_OK &&
            bip32_key_from_parent_path(&acct, path, 2, BIP32_FLAG_KEY_PUBLIC, &child) == WALLY_OK &&
            wally_bip32_key_to_addr_segwit(&child, "bc", 0, &a58) == WALLY_OK) {
            chk("descriptor xpub re-derives 0/0", a58, "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu");
            wally_free_string(a58);
        } else {
            printf("FAIL: descriptor xpub roundtrip\n");
            fails++;
        }
    } else {
        printf("FAIL: descriptor xpub not found\n");
        fails++;
    }

    // BlueWallet pairing export: key origin + SLIP-132 zpub. The zpub is the
    // BIP84 document's own account-0 vector, so this proves the whole encode.
    {
        char bw[192];
        if (kiss_session_bw_export(bw, sizeof bw) != 0) {
            printf("FAIL: bw export rc\n"); fails++;
        } else {
            chk("bw export = origin + BIP84 vector zpub", bw,
                "[73c5da0a/84'/0'/0']"
                "zpub6rFR7y4Q2AijBEqTUquhVz398htDFrtymD9xYYfG1m4wAcvPhXNfE3EfH1r1"
                "ADqtfSdVCToUG868RvUUkgDKf31mGDtKsAYz2oz2AGutZYs");
        }
        // testnet: vpub prefix (no published vector; prefix + origin checked)
        kiss_set_network(1);
        if (kiss_session_bw_export(bw, sizeof bw) != 0) {
            printf("FAIL: bw export testnet rc\n"); fails++;
        } else {
            chkb("bw export testnet origin+vpub",
                 strncmp(bw, "[73c5da0a/84'/1'/0']vpub", 24) == 0);
        }
        kiss_set_network(0);
    }

    // ---- step 5: PSBT parse / verify / sign ----
    printf("---- step 5: PSBT ----\n");
    if (fixture_keys() != 0) { printf("FAIL: psbt fixture keys\n"); return 1; }

    // 4096, not 1024: a PSBT that carries the full previous transaction for
    // every input -- the shape that proves its own amounts -- is several times
    // the size of one that only claims them. Same ceiling the device has.
    uint8_t pb[4096], sb[4096];
    size_t pl, sw = 0;
    wpsbt_summary_t sum;

    pl = mk_psbt(MUT_NONE, pb, sizeof pb);
    chkb("psbt fixture serializes", pl > 100);
    chki("psbt load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("psbt status READY", sum.status, WPSBT_READY);
    chki("psbt n_in", sum.n_in, 1);
    chki("psbt n_out", sum.n_out, 2);
    chki("psbt in_sats", (long long)sum.in_sats, 100000);
    chki("psbt send", (long long)sum.send_sats, 60000);
    chki("psbt change", (long long)sum.change_sats, 39000);
    chki("psbt fee", (long long)sum.fee_sats, 1000);
    chki("psbt rbf", sum.rbf, 1);
    chki("psbt locktime", sum.locktime, 0);
    chkb("psbt out0 external", !sum.outs[0].is_change);
    chk("psbt out0 addr", sum.outs[0].addr, t_ext_addr);
    chkb("psbt out1 change re-derived", sum.outs[1].is_change);
    chki("psbt out1 on the change branch", (int)sum.outs[1].branch, 1);
    chk("psbt out1 addr", sum.outs[1].addr, "bc1q8c6fshw2dlwun7ekn9qwf37cu2rn755upcp6el");
    chkb("psbt est_vsize sane", sum.est_vsize >= 130 && sum.est_vsize <= 150);
    chki("psbt fee rate x10", sum.fee_rate_x10, sum.est_vsize ? 10000 / sum.est_vsize : -1);

    {   // DETAILS accessor: per-input facts + the unsigned txid (final for segwit)
        wpsbt_details_t det;
        chki("psbt details rc", kiss_psbt_details(&det), 0);
        chki("details version", det.version, 2);
        chki("details locktime", det.locktime, 0);
        chki("details n_in", det.n_in, 1);
        chk("details in0 prev txid", det.ins[0].txid,   // fixture prev = 32x 0xAA
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        chki("details in0 vout", det.ins[0].vout, 0);
        chki("details in0 sats", (long long)det.ins[0].sats, 100000);
        chki("details in0 purpose", det.ins[0].purpose, 84);
        chki("details in0 change", det.ins[0].change, 0);
        chki("details in0 index", det.ins[0].index, 0);
        chkb("details txid final (all segwit)", det.txid_final);
        chkb("details txid is 64 hex", strlen(det.txid) == 64 &&
             strspn(det.txid, "0123456789abcdef") == 64);
        chki("details n_total", det.n_total, 1);

        // a STOPped load must refuse the details page (it presents fields as
        // verified; the verifier just said they are not)
        uint8_t sb2[1024];
        size_t sl2 = mk_psbt(MUT_NO_UTXO, sb2, sizeof sb2);
        wpsbt_summary_t stopsum;
        chki("details stop-load rc", kiss_psbt_load(sb2, sl2, &stopsum), 0);
        chki("details stop status", stopsum.status, WPSBT_STOP);
        chkb("details refused on STOP", kiss_psbt_details(&det) != 0);
        chki("details reload rc", kiss_psbt_load(pb, pl, &sum), 0);  // restore READY
    }

    chki("psbt sign rc", kiss_psbt_sign(sb, sizeof sb, &sw), 0);
    chkb("psbt signed bigger", sw > pl);
    {   // the signed PSBT must finalize + extract to a real tx with a 2-item witness
        struct wally_psbt *sp = NULL;
        struct wally_tx *stx = NULL;
        chkb("signed psbt parses", wally_psbt_from_bytes(sb, sw, 0, &sp) == WALLY_OK);
        if (sp) {
            chkb("signed psbt finalizes", wally_psbt_finalize(sp, 0) == WALLY_OK);
            chkb("signed psbt extracts", wally_psbt_extract(sp, 0, &stx) == WALLY_OK);
        }
        if (stx) {
            size_t vs = 0;
            wally_tx_get_vsize(stx, &vs);
            chkb("actual vsize within 4 of estimate",
                 (long long)vs >= (long long)sum.est_vsize - 4 && vs <= sum.est_vsize + 4);
            chkb("witness has sig+pubkey",
                 stx->inputs[0].witness && stx->inputs[0].witness->num_items == 2);
            wally_tx_free(stx);
        }
        if (sp) wally_psbt_free(sp);
    }
    kiss_psbt_free();

    {   // coordinators hand users base64 as often as binary — loader must sniff it
        char *b64 = NULL;
        pl = mk_psbt(MUT_NONE, pb, sizeof pb);
        chkb("fixture base64-encodes", wally_base64_from_bytes(pb, pl, 0, &b64) == WALLY_OK);
        if (b64) {
            chki("base64 psbt load rc", kiss_psbt_load((const uint8_t *)b64, strlen(b64), &sum), 0);
            chki("base64 psbt READY", sum.status, WPSBT_READY);
            chki("base64 psbt fee", (long long)sum.fee_sats, 1000);
            wally_free_string(b64);
        }
        kiss_psbt_free();
    }

    pl = mk_psbt(MUT_NO_UTXO, pb, sizeof pb);
    chki("no-utxo load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("no-utxo STOP", sum.status, WPSBT_STOP);
    chkb("no-utxo reason says amount", strstr(sum.reason, "amount") != NULL);
    chkb("no-utxo sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    pl = mk_psbt(MUT_BAD_KP_PUB, pb, sizeof pb);
    chki("wrong-keypath-pubkey load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("wrong-keypath-pubkey STOP", sum.status, WPSBT_STOP);
    chkb("wrong-keypath-pubkey reason says pubkey",
         strstr(sum.reason, "pubkey") != NULL);
    chkb("wrong-keypath-pubkey sign refused",
         kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    pl = mk_psbt(MUT_FAKE_CHG, pb, sizeof pb);
    chki("fake-change load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("fake-change STOP", sum.status, WPSBT_STOP);
    chkb("fake-change reason says change", strstr(sum.reason, "change") != NULL);
    chkb("fake-change sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    pl = mk_psbt(MUT_SIGHASH, pb, sizeof pb);
    chki("sighash load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("sighash STOP", sum.status, WPSBT_STOP);
    chkb("sighash reason says sighash", strstr(sum.reason, "sighash") != NULL);
    // The one refusal above that never asserted the refusal. Every sibling in
    // this block ends on a sign-refused line and this one stopped at the
    // verdict, so nothing here covered the gate that matters: STOP reaches
    // kiss_psbt_sign through s_status, and a signature over a sighash this
    // signer does not sign is the whole failure the load gate exists to stop.
    chkb("sighash sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    pl = mk_psbt(MUT_UNKNOWN, pb, sizeof pb);
    chki("unknown load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("unknown STOP", sum.status, WPSBT_STOP);              // don't sign past unknowns
    chki("unknown count", sum.n_unknown, 1);
    chkb("unknown reason says unknown", strstr(sum.reason, "unknown") != NULL);
    chkb("unknown sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    pl = mk_psbt(MUT_HIGH_FEE, pb, sizeof pb);
    chki("high-fee load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("high-fee CAUTION", sum.status, WPSBT_CAUTION);
    chkb("high-fee reason says fee", strstr(sum.reason, "fee") != NULL);
    chkb("high-fee flag set", (sum.caution_flags & WPSBT_C_HIGHFEE) != 0);
    kiss_psbt_free();

    // ---- dust / privacy warnings (CAUTION, never STOP; several can stack) ----
    // clean spend: normal input, normal change, moderate fee -> no cautions
    pl = mk_val_psbt(100000, 60000, 38000, 1, pb, sizeof pb);
    chki("clean load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("clean READY", sum.status, WPSBT_READY);
    chki("clean no caution flags", sum.caution_flags, 0);
    kiss_psbt_free();

    // spending a tiny KISS-owned coin: dust-input privacy warn, still signable
    pl = mk_val_psbt(3000, 2700, 0, 0, pb, sizeof pb);
    chki("dust-input load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("dust-input CAUTION", sum.status, WPSBT_CAUTION);
    chkb("dust-input flag set", (sum.caution_flags & WPSBT_C_DUST_INPUT) != 0);
    chkb("dust-input not STOP-signable", kiss_psbt_sign(sb, sizeof sb, &sw) == 0);
    kiss_psbt_free();

    // small (but above dust) change: privacy warn, not the loud dust-change flag
    pl = mk_val_psbt(100000, 90000, 4000, 1, pb, sizeof pb);
    chki("small-change load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chkb("small-change flag set", (sum.caution_flags & WPSBT_C_SMALL_CHANGE) != 0);
    chkb("small-change not dust-change", (sum.caution_flags & WPSBT_C_DUST_CHANGE) == 0);
    kiss_psbt_free();

    // change below the standardness dust floor (<294 segwit): loud dust-change
    pl = mk_val_psbt(100000, 99500, 200, 1, pb, sizeof pb);
    chki("dust-change load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chkb("dust-change flag set", (sum.caution_flags & WPSBT_C_DUST_CHANGE) != 0);
    chkb("dust-change not small-change", (sum.caution_flags & WPSBT_C_SMALL_CHANGE) == 0);
    kiss_psbt_free();

    // fee-rate backstop (~300 sat/vB): a big send at a fat-finger rate trips the
    // rate check even though the fee is a small SHARE of the send
    pl = mk_val_psbt(2000000, 1900000, 40000, 1, pb, sizeof pb);   // fee 60000 -> ~425 sat/vB
    chki("high-rate load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("high-rate CAUTION", sum.status, WPSBT_CAUTION);
    chkb("high-rate flags high-fee", (sum.caution_flags & WPSBT_C_HIGHFEE) != 0);
    chkb("high-rate share is small", sum.fee_sats * 10 < sum.send_sats);   // not the % check
    kiss_psbt_free();

    // an elevated-but-normal rate below the backstop stays clean (no congestion
    // fatigue): ~140 sat/vB, well under the 300 bar and a small share
    pl = mk_val_psbt(2000000, 1900000, 80000, 1, pb, sizeof pb);   // fee 20000 -> ~140 sat/vB
    chki("moderate-rate load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("moderate-rate READY", sum.status, WPSBT_READY);
    chki("moderate-rate no cautions", sum.caution_flags, 0);
    kiss_psbt_free();

    // The rate helper on its own: an ordinary fee, no size at all, and the
    // reported case, 47 244 640 256 sats over 110 vB, which is 2^32 exactly
    // and used to be stored as zero.
    chki("rate x10 ordinary", (long long)wpsbt_rate_x10(1000, 141), 70);
    chki("rate x10 with no size", (long long)wpsbt_rate_x10(1000, 0), 0);
    chkb("rate x10 at 2^32 is not wrapped",
         wpsbt_rate_x10(47244640256ull, 110) == (1ull << 32));
    {
        wpsbt_summary_t r = { .est_vsize = 110, .send_sats = 500000000000ull,
                              .fee_sats = 47244640256ull };
        r.fee_rate_x10 = wpsbt_rate_x10(r.fee_sats, r.est_vsize);
        chkb("reported case: share alone is under a tenth",
             !wpsbt_fee_share_high(&r));
        chkb("reported case: rate is over the backstop",
             r.fee_rate_x10 > WPSBT_HIGH_RATE_X10);
    }

    // The same backstop where the rate no longer fits its 32 bits. A fee whose
    // rate x10 reaches 2^32 used to wrap to a small number, so a large send at
    // a fee under a tenth of it passed both halves of the check. Sized off this
    // shape's own vsize, so the old cast landed exactly on zero.
    pl = mk_val_psbt(2000000, 1900000, 0, 0, pb, sizeof pb);
    chki("wrap probe load rc", kiss_psbt_load(pb, pl, &sum), 0);
    {
        const uint64_t vs = sum.est_vsize;
        kiss_psbt_free();
        const uint64_t fee = ((1ull << 32) * vs + 9) / 10;   // rate x10 == 2^32
        const uint64_t send = fee * 10 + 1;                  // share under a tenth
        chkb("wrap point: the old cast gives zero",
             (uint32_t)(fee * 10 / vs) == 0);
        pl = mk_val_psbt(send + fee, send, 0, 0, pb, sizeof pb);
        chki("wrap load rc", kiss_psbt_load(pb, pl, &sum), 0);
        chkb("wrap fee is the one sized", sum.fee_sats == fee);
        chkb("wrap share is small", !wpsbt_fee_share_high(&sum));
        chkb("wrap rate is the full 64 bit value",
             sum.fee_rate_x10 == (1ull << 32));
        chki("wrap CAUTION", sum.status, WPSBT_CAUTION);
        chkb("wrap flags high-fee", (sum.caution_flags & WPSBT_C_HIGHFEE) != 0);
        kiss_psbt_free();
    }

    // ---- change parked past every scanner's window ----
    // The attack needs only the account xpub: compute the address at a far-out
    // index, hand it back as change, and the signer confirms it is genuinely
    // ours -- because it is. Nothing takes the coins, but no coordinator scans
    // that far, so the owner is told their money is gone.
    //
    // Both sides of the bar, on purpose. A check that fired on everything would
    // pass the second of these exactly as a dead one fails the first, and the
    // dead direction is the one that ships quietly.
    pl = mk_typed_psbt(WSCRIPT_NATIVE, 84, WPSBT_GAP_INDEX - 1, pb, sizeof pb);
    chki("gap: under the bar loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap: under the bar is READY", sum.status, WPSBT_READY);
    chki("gap: under the bar raises nothing", sum.caution_flags, 0);
    chkb("gap: index reported", sum.outs[1].is_change &&
                                sum.outs[1].index == WPSBT_GAP_INDEX - 1);
    kiss_psbt_free();

    pl = mk_typed_psbt(WSCRIPT_NATIVE, 84, WPSBT_GAP_INDEX, pb, sizeof pb);
    chki("gap: at the bar loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap: at the bar CAUTIONs", sum.status, WPSBT_CAUTION);
    chkb("gap: at the bar flags gap-change",
         (sum.caution_flags & WPSBT_C_GAP_CHANGE) != 0);
    kiss_psbt_free();

    // The shape psbt_faker's TX-17 actually sends.
    pl = mk_typed_psbt(WSCRIPT_NATIVE, 84, 99999, pb, sizeof pb);
    chki("gap: 99999 loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap: 99999 CAUTIONs", sum.status, WPSBT_CAUTION);
    chkb("gap: 99999 flags gap-change",
         (sum.caution_flags & WPSBT_C_GAP_CHANGE) != 0);
    // Still change, still ours, still signable once acked -- that is the whole
    // reason this is a caution and not a refusal.
    chkb("gap: 99999 is still change", sum.outs[1].is_change);
    chkb("gap: 99999 index reported", sum.outs[1].index == 99999);
    kiss_psbt_free();

    // A busy wallet: the coin being spent is change from address 1400, so
    // the change chain has been used that far and change at 1500 is ordinary.
    // The bar counts from the lowest input on the same chain, not from zero.
    pl = mk_typed_psbt_at(WSCRIPT_NATIVE, 84, 1, 1400, 1500, 1, pb, sizeof pb);
    chki("gap busy: loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap busy: floor is input + bar", (int)sum.outs[1].gap_floor,
         1400 + WPSBT_GAP_INDEX);
    chki("gap busy: change near the input is READY", sum.status, WPSBT_READY);
    chki("gap busy: raises nothing", sum.caution_flags, 0);
    kiss_psbt_free();

    pl = mk_typed_psbt_at(WSCRIPT_NATIVE, 84, 1, 1400,
                          1400 + WPSBT_GAP_INDEX - 1, 1,
                          pb, sizeof pb);
    chki("gap busy: under the bar loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap busy: under the bar raises nothing", sum.caution_flags, 0);
    kiss_psbt_free();

    pl = mk_typed_psbt_at(WSCRIPT_NATIVE, 84, 1, 1400,
                          1400 + WPSBT_GAP_INDEX, 1,
                          pb, sizeof pb);
    chki("gap busy: at the bar loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap busy: at the bar CAUTIONs", sum.status, WPSBT_CAUTION);
    chkb("gap busy: at the bar flags gap-change",
         (sum.caution_flags & WPSBT_C_GAP_CHANGE) != 0);
    kiss_psbt_free();

    // The same busy spend with only a witness_utxo behind the input: nothing
    // binds that script to the coin being spent, so it cannot raise the floor
    // and the change at 1500 is past the bar of 1000.
    pl = mk_typed_psbt_at(WSCRIPT_NATIVE, 84, 1, 1400, 1500, 0, pb, sizeof pb);
    chki("gap unproven: loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap unproven: floor is the bar alone", (int)sum.outs[1].gap_floor,
         WPSBT_GAP_INDEX);
    chkb("gap unproven: flags gap-change",
         (sum.caution_flags & WPSBT_C_GAP_CHANGE) != 0);
    kiss_psbt_free();

    // The chains are scanned apart: a shop's RECEIVE coin at 1400 says
    // nothing about how far its change chain was looked at, so change at
    // 1/1500 is past the bar of a change chain with no input on it.
    pl = mk_typed_psbt_at(WSCRIPT_NATIVE, 84, 0, 1400, 1500, 1, pb, sizeof pb);
    chki("gap other chain: loads", kiss_psbt_load(pb, pl, &sum), 0);
    chki("gap other chain: floor is the bar alone",
         (int)sum.outs[1].gap_floor, WPSBT_GAP_INDEX);
    chki("gap other chain: CAUTIONs", sum.status, WPSBT_CAUTION);
    chkb("gap other chain: flags gap-change",
         (sum.caution_flags & WPSBT_C_GAP_CHANGE) != 0);
    kiss_psbt_free();

    // ---- BIP370: a signed PSBTv2 must stop saying it is modifiable ----
    // wally clears these bits inside wally_psbt_add_input_signature, which is
    // the hand-rolled API. This signer goes through wally_psbt_sign_bip32,
    // which never touches them -- so before the fix a signed v2 went back to
    // the coordinator still reading TX_MODIFIABLE=0x03: permission to add
    // inputs and outputs, over a SIGHASH_ALL signature any such edit destroys.
    {
        struct wally_psbt *v2 = NULL;
        uint8_t vb[4096];
        size_t vl = 0, mf = 0xFF;
        pl = mk_typed_psbt(WSCRIPT_NATIVE, 84, 0, pb, sizeof pb);
        chkb("v2 modifiable: fixture built",
             wally_psbt_from_bytes(pb, pl, 0, &v2) == WALLY_OK &&
             wally_psbt_set_version(v2, 0, WALLY_PSBT_VERSION_2) == WALLY_OK &&
             wally_psbt_set_tx_modifiable_flags(v2, 3) == WALLY_OK &&
             wally_psbt_to_bytes(v2, 0, vb, sizeof vb, &vl) == WALLY_OK && vl);
        wally_psbt_free(v2); v2 = NULL;

        chki("v2 modifiable: load rc", kiss_psbt_load(vb, vl, &sum), 0);
        chki("v2 modifiable: READY", sum.status, WPSBT_READY);
        chki("v2 modifiable: sign rc", kiss_psbt_sign(sb, sizeof sb, &sw), 0);
        chkb("v2 modifiable: signed output re-parses",
             wally_psbt_from_bytes(sb, sw, 0, &v2) == WALLY_OK &&
             wally_psbt_get_tx_modifiable_flags(v2, &mf) == WALLY_OK);
        chki("v2 modifiable: flags cleared by signing", (int)mf, 0);
        wally_psbt_free(v2);
        kiss_psbt_free();
    }

    // combo: tiny input + tiny change + high fee -> all three flags coexist
    pl = mk_val_psbt(4000, 3000, 200, 1, pb, sizeof pb);
    chki("combo load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("combo CAUTION", sum.status, WPSBT_CAUTION);
    chkb("combo has high-fee", (sum.caution_flags & WPSBT_C_HIGHFEE) != 0);
    chkb("combo has dust-input", (sum.caution_flags & WPSBT_C_DUST_INPUT) != 0);
    chkb("combo has dust-change", (sum.caution_flags & WPSBT_C_DUST_CHANGE) != 0);
    kiss_psbt_free();

    // ---- merging coins: the bar sits above everyday coin selection ----
    // one under the bar: four ordinary coins is still a wallet picking inputs,
    // and warning there would be the fatigue the threshold exists to avoid
    pl = mk_nin_psbt(WPSBT_MERGE_INS - 1, 100000, 8000, pb, sizeof pb);
    chki("under-merge load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("under-merge input count", (int)sum.n_in, WPSBT_MERGE_INS - 1);
    chki("under-merge READY", sum.status, WPSBT_READY);
    chki("under-merge no cautions", sum.caution_flags, 0);
    kiss_psbt_free();

    // at the bar: flagged, still signable, and no other flag rides along (the
    // coins are ordinary and the fee is moderate, so this is the merge alone)
    pl = mk_nin_psbt(WPSBT_MERGE_INS, 100000, 10000, pb, sizeof pb);
    chki("merge load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("merge input count", (int)sum.n_in, WPSBT_MERGE_INS);
    chki("merge address count", (int)sum.n_in_addr, WPSBT_MERGE_INS);
    chki("merge CAUTION", sum.status, WPSBT_CAUTION);
    chki("merge flag alone", sum.caution_flags, WPSBT_C_MERGE_INS);
    chkb("merge reason says merging", strstr(sum.reason, "merging") != NULL);
    chkb("merge still signable", kiss_psbt_sign(sb, sizeof sb, &sw) == 0);
    kiss_psbt_free();

    // ---- and it counts ADDRESSES, not coins ----
    //
    // The same coin count, all of it on one reused address. Nothing here is
    // being revealed: anyone watching that address already knew those coins
    // shared an owner, and the privacy was spent when it was handed out twice,
    // not now. Counting inputs called this the worst kind of consolidation and
    // put a warning in front of an owner who could do nothing about it -- which
    // is the fatigue that makes the real one get waved through.
    pl = mk_nin_psbt_ex(WPSBT_MERGE_INS + 3, 100000, 10000, NIN_REUSE,
                        pb, sizeof pb);
    chki("reuse load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("reuse input count", (int)sum.n_in, WPSBT_MERGE_INS + 3);
    chki("reuse address count", (int)sum.n_in_addr, 1);
    chki("reuse READY", sum.status, WPSBT_READY);
    chki("reuse no merge caution", sum.caution_flags & WPSBT_C_MERGE_INS, 0);
    kiss_psbt_free();

    // a sweep of tiny coins stacks the merge flag on the dust-input one: they
    // answer different questions (how many are tied together vs who sent them)
    pl = mk_nin_psbt(WPSBT_MERGE_INS + 2, 3000, 2000, pb, sizeof pb);
    chki("merge-dust load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chkb("merge-dust has merge", (sum.caution_flags & WPSBT_C_MERGE_INS) != 0);
    chkb("merge-dust has dust-input", (sum.caution_flags & WPSBT_C_DUST_INPUT) != 0);
    kiss_psbt_free();

    // ---- one account, and only one ----
    //
    // path_purpose_for_coin pins the account at 0h, so this signer signs coins
    // from the account it exports and from no other. That is the reason there
    // is no mixed-account caution to raise: a second account does not produce a
    // transaction to warn about, it produces a REFUSAL, and the two tests below
    // are what say so. A screen naming the account would be naming a constant.
    pl = mk_acct_psbt(0, 0, 0, 0xFFFFFFFD, pb, sizeof pb);
    chki("one-account load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("one-account READY", sum.status, WPSBT_READY);
    chki("one-account no cautions", sum.caution_flags, 0);
    kiss_psbt_free();

    pl = mk_acct_psbt(0, 3, 0, 0xFFFFFFFD, pb, sizeof pb);
    chki("second-account load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("second-account STOP", sum.status, WPSBT_STOP);
    chkb("second-account reason names the path",
         strstr(sum.reason, "derivation path") != NULL);
    kiss_psbt_free();

    // ---- a locktime binds only when an input asks it to ----
    //
    // Same transaction twice, one field apart. All-final sequences leave the
    // locktime as decoration a node ignores, and coordinators do leave stale
    // ones behind -- so a screen that announced this pair would be announcing
    // nothing, on the screen that can least afford it.
    pl = mk_acct_psbt(0, 0, 5127853, 0xFFFFFFFD, pb, sizeof pb);
    chki("locked load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("locked locktime", (int)sum.locktime, 5127853);
    chkb("locked binds", sum.lock_binds);
    // A fact, never a caution: the signer cannot see the chain tip, so it
    // cannot tell an ordinary anti-fee-sniping locktime from a real delay.
    chki("locked raises nothing", sum.caution_flags, 0);
    chki("locked READY", sum.status, WPSBT_READY);
    kiss_psbt_free();

    pl = mk_acct_psbt(0, 0, 5127853, 0xFFFFFFFF, pb, sizeof pb);
    chki("final-seq load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("final-seq locktime", (int)sum.locktime, 5127853);
    chkb("final-seq does not bind", !sum.lock_binds);
    chkb("final-seq is not replaceable", !sum.rbf);
    kiss_psbt_free();

    // ---- an absolute lock is a height below 500,000,000 and a time above ----
    chkb("lock 499999999 is a height", !wpsbt_lock_is_time(499999999u));
    chkb("lock 500000000 is a time", wpsbt_lock_is_time(500000000u));
    chkb("lock max is a time", wpsbt_lock_is_time(0xFFFFFFFFu));
    {
        unsigned y, mo, d, h, mi;
        wpsbt_utc(500000000u, &y, &mo, &d, &h, &mi);
        chkb("utc threshold is 1985-11-05 00:53",
             y == 1985 && mo == 11 && d == 5 && h == 0 && mi == 53);
        wpsbt_utc(951782400u, &y, &mo, &d, &h, &mi);
        chkb("utc leap day 2000-02-29", y == 2000 && mo == 2 && d == 29 && h == 0);
        wpsbt_utc(951868799u, &y, &mo, &d, &h, &mi);
        chkb("utc last second of 2000-02-29",
             y == 2000 && mo == 2 && d == 29 && h == 23 && mi == 59);
        wpsbt_utc(1767225599u, &y, &mo, &d, &h, &mi);
        chkb("utc year end 2025-12-31 23:59",
             y == 2025 && mo == 12 && d == 31 && h == 23 && mi == 59);
        wpsbt_utc(0xFFFFFFFFu, &y, &mo, &d, &h, &mi);
        chkb("utc max is 2106-02-07 06:28",
             y == 2106 && mo == 2 && d == 7 && h == 6 && mi == 28);
    }
    // A lock set as a date binds exactly as a height does, and the same
    // all-final sequences switch it off.
    pl = mk_acct_psbt(0, 0, 1793534400u, 0xFFFFFFFD, pb, sizeof pb);
    chki("time lock load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chkb("time lock binds", sum.lock_binds);
    chkb("time lock reads as a time", wpsbt_lock_is_time(sum.locktime));
    chki("time lock raises nothing", sum.caution_flags, 0);
    kiss_psbt_free();
    pl = mk_acct_psbt(0, 0, 1793534400u, 0xFFFFFFFF, pb, sizeof pb);
    chki("final-seq time lock load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chkb("final-seq time lock does not bind", !sum.lock_binds);
    kiss_psbt_free();

    // ---- BIP68: an input can ask its coin for a minimum age ----
    // The decoder alone, on every shape the rule has.
    {
        uint32_t age = 99;
        chki("bip68 disabled flag", wpsbt_rel_lock(2, (1u << 31) | 144, &age),
             WPSBT_REL_NONE);
        chki("bip68 version 1 ignores it", wpsbt_rel_lock(1, 144, &age),
             WPSBT_REL_NONE);
        chki("bip68 zero blocks asks nothing", wpsbt_rel_lock(2, 0, &age),
             WPSBT_REL_NONE);
        chki("bip68 zero time asks nothing", wpsbt_rel_lock(2, 1u << 22, &age),
             WPSBT_REL_NONE);
        chki("bip68 zero leaves age zero", (int)age, 0);
        chki("bip68 rbf sequence is no lock",
             wpsbt_rel_lock(2, 0xFFFFFFFD, &age), WPSBT_REL_NONE);
        chki("bip68 final sequence is no lock",
             wpsbt_rel_lock(2, 0xFFFFFFFF, &age), WPSBT_REL_NONE);
        chki("bip68 blocks", wpsbt_rel_lock(2, 144, &age), WPSBT_REL_BLOCKS);
        chki("bip68 blocks age", (int)age, 144);
        chki("bip68 unused bits ignored", wpsbt_rel_lock(2, 0x003F0090, &age),
             WPSBT_REL_BLOCKS);
        chki("bip68 unused bits age", (int)age, 144);
        chki("bip68 time", wpsbt_rel_lock(2, (1u << 22) | 1, &age), WPSBT_REL_TIME);
        chki("bip68 time is 512 s units", (int)age, 512);
        chki("bip68 longest time", wpsbt_rel_lock(2, (1u << 22) | 0xFFFF, &age),
             WPSBT_REL_TIME);
        chki("bip68 longest time age", (int)age, 33553920);
    }
    // Through the verifier, in PSBTv0 and PSBTv2, with the two inputs asking in
    // different units. Re-sequenced after the build so each input differs.
    for (int v2 = 0; v2 < 2; v2++) {
        struct wally_psbt *p = NULL;
        uint8_t vb[4096];
        size_t vl = 0;
        pl = mk_acct_psbt(0, 0, 0, 0xFFFFFFFD, pb, sizeof pb);
        int ok = wally_psbt_from_bytes(pb, pl, 0, &p) == WALLY_OK;
        if (ok) { p->tx->inputs[0].sequence = 144; p->tx->inputs[1].sequence = (1u << 22) | 10; }
        ok = ok && (!v2 || wally_psbt_set_version(p, 0, WALLY_PSBT_VERSION_2) == WALLY_OK) &&
             wally_psbt_to_bytes(p, 0, vb, sizeof vb, &vl) == WALLY_OK;
        wally_psbt_free(p);
        chkb(v2 ? "bip68 v2 mixed: built" : "bip68 v0 mixed: built", ok && vl);
        chki("bip68 mixed: load rc", kiss_psbt_load(vb, vl, &sum), 0);
        chki("bip68 mixed: both inputs counted", (int)sum.n_rel_lock, 2);
        chki("bip68 mixed: block age", (int)sum.rel_blocks_max, 144);
        chki("bip68 mixed: time age", (int)sum.rel_secs_max, 5120);
        chkb("bip68 mixed: still replaceable", sum.rbf);
        chkb("bip68 mixed: no absolute lock", !sum.lock_binds);
        chki("bip68 mixed: refused", sum.status, WPSBT_STOP);
        chkb("bip68 mixed: sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
        kiss_psbt_free();
    }
    // A version 1 transaction carries the same numbers and asks nothing.
    {
        struct wally_psbt *p = NULL;
        uint8_t vb[4096];
        size_t vl = 0;
        pl = mk_acct_psbt(0, 0, 0, 144, pb, sizeof pb);
        int ok = wally_psbt_from_bytes(pb, pl, 0, &p) == WALLY_OK;
        if (ok) p->tx->version = 1;
        ok = ok && wally_psbt_to_bytes(p, 0, vb, sizeof vb, &vl) == WALLY_OK;
        wally_psbt_free(p);
        chkb("bip68 v1: built", ok && vl);
        chki("bip68 v1: load rc", kiss_psbt_load(vb, vl, &sum), 0);
        chki("bip68 v1: no relative lock", (int)sum.n_rel_lock, 0);
        chkb("bip68 v1: not refused", sum.status != WPSBT_STOP);
        kiss_psbt_free();
    }
    // Every input is counted, not only the WPSBT_MAX_INS the details list.
    {
        struct wally_psbt *p = NULL;
        uint8_t vb[4096];
        size_t vl = 0;
        pl = mk_nin_psbt_ex(WPSBT_MAX_INS, 100000, 10000, NIN_PROVE, pb, sizeof pb);
        int ok = wally_psbt_from_bytes(pb, pl, 0, &p) == WALLY_OK;
        for (size_t i = 0; ok && i < p->tx->num_inputs; i++)
            p->tx->inputs[i].sequence = (uint32_t)(i + 1);
        ok = ok && wally_psbt_to_bytes(p, 0, vb, sizeof vb, &vl) == WALLY_OK;
        wally_psbt_free(p);
        chkb("bip68 all inputs: built", ok && vl);
        chki("bip68 all inputs: load rc", kiss_psbt_load(vb, vl, &sum), 0);
        chki("bip68 all inputs: counted", (int)sum.n_rel_lock, WPSBT_MAX_INS);
        chki("bip68 all inputs: largest age", (int)sum.rel_blocks_max, WPSBT_MAX_INS);
        kiss_psbt_free();
    }

    {   // The largest proven-input fixture still fits the scan/input ceiling,
        // but adding one signature map entry per input legitimately takes the
        // result past it. Signing and QR output therefore need their own bound:
        // otherwise the owner reviews a valid transaction and only learns it
        // cannot be returned after completing HOLD TO SIGN.
        uint8_t signed_big[QRT_MAX_SIGNED_PSBT];
        size_t signed_len = 0;
        pl = mk_nin_psbt_ex(WPSBT_MAX_INS, 100000, 10000, NIN_PROVE,
                            pb, sizeof pb);
        chkb("max-input PSBT fits the scan ceiling",
             pl > 0 && pl <= QRT_MAX_PSBT);
        chki("max-input PSBT load rc", kiss_psbt_load(pb, pl, &sum), 0);
        chki("max-input PSBT count", (int)sum.n_in, WPSBT_MAX_INS);
        chki("max-input PSBT signs into signed ceiling",
             kiss_psbt_sign(signed_big, sizeof signed_big, &signed_len), 0);
        chkb("max-input signed PSBT exceeds the scan ceiling",
             signed_len > QRT_MAX_PSBT && signed_len <= sizeof signed_big);
        kiss_psbt_free();
    }

    // ---- amounts declared vs amounts proven --------------------------------
    // BIP143 signs the amount of the input being signed and nothing else, so a
    // coordinator can run two sessions, name a different (individually true)
    // amount in each, and combine one valid signature per input. The tx that
    // broadcasts pays a fee neither screen showed. Nothing in a single PSBT can
    // rule that out, so with two or more inputs whose amounts are only CLAIMED
    // this is a caution the owner must accept, and the fee row says unverified.
    // It was a refusal, which turned away ordinary multi-input sends from
    // BlueWallet and from Sparrow over QR; see kiss_psbt.c.

    // one input: the lie lands in that input's own sighash and breaks it, so a
    // bare witness_utxo is enough and there is nothing to warn about
    pl = mk_nin_psbt_ex(1, 100000, 1000, NIN_CLAIM, pb, sizeof pb);
    chki("1-in unproven load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("1-in unproven READY", sum.status, WPSBT_READY);
    chki("1-in unproven no cautions", sum.caution_flags, 0);
    chki("1-in unproven count", (int)sum.n_unproven_in, 1);
    kiss_psbt_free();

    // BlueWallet's shape: P2WPKH inputs carrying a witness_utxo and no previous
    // transaction. Signable after the owner accepts the one row that says so.
    pl = mk_nin_psbt_ex(2, 100000, 2000, NIN_CLAIM, pb, sizeof pb);
    chki("2-in unproven load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("2-in unproven CAUTION", sum.status, WPSBT_CAUTION);
    chki("2-in unproven flag alone", sum.caution_flags, WPSBT_C_UNVERIFIED_AMT);
    chki("2-in unproven count", (int)sum.n_unproven_in, 2);
    chkb("2-in unproven reason", strstr(sum.reason, "not verified") != NULL);
    chkb("2-in unproven fee still summed", sum.fee_sats == 2000);
    { wpsbt_details_t dt; chki("2-in unproven has details",
                               kiss_psbt_details(&dt), 0); }
    chki("2-in unproven signs", kiss_psbt_sign(sb, sizeof sb, &sw), 0);
    chkb("2-in unproven signed bytes", sw > 0);
    kiss_psbt_free();

    // Sparrow over QR: three such inputs, carried as an animated UR the way
    // Sparrow shows it, reassembled by the same parser the camera feeds.
    {
        uint8_t got[QRT_MAX_PSBT];
        size_t gl = 0;
        int ok = 0;
        pl = mk_nin_psbt_ex(3, 100000, 3000, NIN_CLAIM, pb, sizeof pb);
        qrt_encoder_t *e = qrt_encoder_new_frag(QRT_FMT_UR, pb, pl, 100);
        qrt_parser_t *qp = qrt_parser_new();
        if (e && qp) {
            static char part[4096];
            chkb("3-in UR is animated", qrt_encoder_parts(e) > 1);
            for (int k = 0; k < 200 && !qrt_parser_complete(qp); k++)
                if (qrt_encoder_next(e, part, sizeof part) != 0 ||
                    qrt_parser_feed(qp, part, strlen(part)) < 0) break;
            ok = qrt_parser_complete(qp) &&
                 qrt_parser_result(qp, got, sizeof got, &gl) == 0;
        }
        if (e) qrt_encoder_free(e);
        if (qp) qrt_parser_free(qp);
        chkb("3-in UR reassembles", ok && gl == pl && memcmp(got, pb, pl) == 0);
        chki("3-in UR load rc", kiss_psbt_load(got, gl, &sum), 0);
        chki("3-in UR CAUTION", sum.status, WPSBT_CAUTION);
        chki("3-in UR flag alone", sum.caution_flags, WPSBT_C_UNVERIFIED_AMT);
        chki("3-in UR count", (int)sum.n_unproven_in, 3);
        chki("3-in UR signs", kiss_psbt_sign(sb, sizeof sb, &sw), 0);
        kiss_psbt_free();
    }

    // Two inputs naming one coin, with two different claimed amounts: the
    // coordinator contradicting itself, and a tx no node accepts. Refused.
    {
        struct wally_psbt *p = NULL;
        uint8_t vb[4096];
        size_t vl = 0;
        pl = mk_nin_psbt_ex(2, 100000, 2000, NIN_CLAIM, pb, sizeof pb);
        int ok = wally_psbt_from_bytes(pb, pl, 0, &p) == WALLY_OK &&
                 p->tx && p->tx->num_inputs == 2;
        if (ok) {
            memcpy(p->tx->inputs[1].txhash, p->tx->inputs[0].txhash, 32);
            p->tx->inputs[1].index = p->tx->inputs[0].index;
            p->inputs[1].witness_utxo->satoshi = 150000;
            ok = wally_psbt_to_bytes(p, 0, vb, sizeof vb, &vl) == WALLY_OK;
        }
        wally_psbt_free(p);
        chkb("same coin twice: built", ok && vl);
        chki("same coin twice: load rc", kiss_psbt_load(vb, vl, &sum), 0);
        chki("same coin twice: STOP", sum.status, WPSBT_STOP);
        chkb("same coin twice: reason", strstr(sum.reason, "same coin") != NULL);
        chkb("same coin twice: sign refused",
             kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
        kiss_psbt_free();
    }

    // the same two coins with their previous transactions attached: nothing left
    // to lie about, so there is nothing to accept either.
    pl = mk_nin_psbt_ex(2, 100000, 2000, NIN_PROVE, pb, sizeof pb);
    chkb("2-in proven builds", pl > 0);
    chki("2-in proven load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("2-in proven READY", sum.status, WPSBT_READY);
    chki("2-in proven no cautions", sum.caution_flags, 0);
    chki("2-in proven count zero", (int)sum.n_unproven_in, 0);
    kiss_psbt_free();

    // proving costs bytes, and that is the whole reason a coordinator skips it
    {
        uint8_t pa[4096];
        size_t bare = mk_nin_psbt_ex(2, 100000, 2000, NIN_CLAIM, pa, sizeof pa);
        size_t full = mk_nin_psbt_ex(2, 100000, 2000, NIN_PROVE, pb, sizeof pb);
        chkb("previous transactions make the PSBT bigger", full > bare);
    }

    // A witness_utxo that contradicts the previous transaction is a coordinator
    // disagreeing with itself about a coin. Refuse rather than pick a side --
    // and note the amount reading LOW is the theft direction, so the one sat
    // difference here is not a rounding question.
    pl = mk_nin_psbt_ex(1, 100000, 1000, NIN_LIE, pb, sizeof pb);
    chki("contradiction load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("contradiction STOP", sum.status, WPSBT_STOP);
    chkb("contradiction reason", strstr(sum.reason, "previous transaction") != NULL);
    chkb("contradiction refuses to sign", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    // The same contradiction with the witness_utxo one sat UNDER the previous
    // transaction: the direction that makes the fee on screen read low.
    pl = mk_nin_psbt_ex(1, 100000, 1000, NIN_LIE_LOW, pb, sizeof pb);
    chki("understated load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("understated STOP", sum.status, WPSBT_STOP);
    chkb("understated reason", strstr(sum.reason, "previous transaction") != NULL);
    chkb("understated refuses to sign", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    // An input that arrives already finalized, with both amount records taken
    // off it, cannot be counted toward the fee and must be refused. A
    // finalized input carries no derivation either: the serializer drops it,
    // as BIP174 says a finalizer does, so this is the shape that arrives.
    {
        struct wally_psbt *p = NULL;
        struct wally_tx_witness_stack *ws = NULL;
        uint8_t vb[4096], junk[72];
        size_t vl = 0;
        memset(junk, 0x30, sizeof junk);
        pl = mk_nin_psbt_ex(2, 100000, 2000, NIN_PROVE, pb, sizeof pb);
        int ok = wally_psbt_from_bytes(pb, pl, 0, &p) == WALLY_OK &&
                 wally_tx_witness_stack_init_alloc(2, &ws) == WALLY_OK &&
                 wally_tx_witness_stack_add(ws, junk, sizeof junk) == WALLY_OK &&
                 wally_tx_witness_stack_add(ws, junk, 33) == WALLY_OK &&
                 wally_psbt_set_input_final_witness(p, 1, ws) == WALLY_OK &&
                 wally_psbt_set_input_utxo(p, 1, NULL) == WALLY_OK &&
                 wally_psbt_set_input_witness_utxo(p, 1, NULL) == WALLY_OK &&
                 wally_psbt_to_bytes(p, 0, vb, sizeof vb, &vl) == WALLY_OK;
        if (ws) wally_tx_witness_stack_free(ws);
        wally_psbt_free(p);
        p = NULL;
        // Check the shape that reaches the device, not the one asked for.
        ok = ok && wally_psbt_from_bytes(vb, vl, 0, &p) == WALLY_OK &&
             !p->inputs[1].utxo && !p->inputs[1].witness_utxo &&
             p->inputs[1].final_witness && !p->inputs[1].keypaths.num_items;
        wally_psbt_free(p);
        chkb("finalized no amount: built", ok && vl);
        chki("finalized no amount: load rc", kiss_psbt_load(vb, vl, &sum), 0);
        chki("finalized no amount: STOP", sum.status, WPSBT_STOP);
        chkb("finalized no amount: sign refused",
             kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
        kiss_psbt_free();
    }

    // THE regression for the precedence flip: PROVE and OMIT are the same
    // transaction spending the same outpoint for the same amount, differing
    // only in whether the proof rides along. Reading the amount off the
    // previous transaction instead of the witness_utxo must not move a single
    // byte of the signature, or this change quietly broke every signer that
    // ever co-signed with this one.
    //
    // ONE input, so both halves are READY and signable without a caution in
    // between: the property is per input, and this is the plainest case of it.
    {
        uint8_t sa[4096], sbb[4096];
        size_t wa = 0, wb = 0;
        pl = mk_nin_psbt_ex(1, 100000, 2000, NIN_OMIT, pb, sizeof pb);
        chki("omit load rc", kiss_psbt_load(pb, pl, &sum), 0);
        chki("omit is the unproven one", (int)sum.n_unproven_in, 1);
        chki("omit still READY at one input", sum.status, WPSBT_READY);
        chki("omit sign rc", kiss_psbt_sign(sa, sizeof sa, &wa), 0);
        kiss_psbt_free();

        pl = mk_nin_psbt_ex(1, 100000, 2000, NIN_PROVE, pb, sizeof pb);
        chki("prove load rc", kiss_psbt_load(pb, pl, &sum), 0);
        chki("prove sign rc", kiss_psbt_sign(sbb, sizeof sbb, &wb), 0);
        kiss_psbt_free();

        // the serialized PSBTs differ (one carries the previous transactions),
        // so compare the thing that must not move: the signatures themselves
        char fa[9], fb[9];
        chki("omit sig fingerprint rc", kiss_psbt_sig_fingerprint(sa, wa, fa), 0);
        chki("prove sig fingerprint rc", kiss_psbt_sig_fingerprint(sbb, wb, fb), 0);
        chk("proof does not change the signature", fa, fb);
    }

    // DETAILS says WHICH coin: the per-input mark the verify row cannot carry.
    pl = mk_nin_psbt_ex(1, 100000, 2000, NIN_CLAIM, pb, sizeof pb);
    chki("details unproven load rc", kiss_psbt_load(pb, pl, &sum), 0);
    {
        wpsbt_details_t dt;
        chki("details unproven rc", kiss_psbt_details(&dt), 0);
        chki("details unproven n_in", dt.n_in, 1);
        chkb("details in0 not proven", !dt.ins[0].proven);
    }
    kiss_psbt_free();
    pl = mk_nin_psbt_ex(2, 100000, 2000, NIN_PROVE, pb, sizeof pb);
    chki("details proven load rc", kiss_psbt_load(pb, pl, &sum), 0);
    {
        wpsbt_details_t dt;
        chki("details proven rc", kiss_psbt_details(&dt), 0);
        chkb("details in0 proven", dt.ins[0].proven);
        chkb("details in1 proven", dt.ins[1].proven);
    }
    kiss_psbt_free();

    // ---- amount sanity: consensus cap + no unsigned wraparound ----
    // outputs > inputs must STOP with fee_sats untouched (display safety: the
    // verify screen renders send+fee, which stays sane on this path)
    pl = mk_val_psbt(50000, 60000, 10000, 1, pb, sizeof pb);
    chki("exceed load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("exceed STOP", sum.status, WPSBT_STOP);
    chkb("exceed reason", strstr(sum.reason, "exceed") != NULL);
    chkb("exceed fee zero", sum.fee_sats == 0);
    chkb("exceed display no underflow", sum.send_sats + sum.fee_sats == 60000);
    kiss_psbt_free();

    // absurd per-amount values (> 21M BTC): wally's own builders AND parser
    // refuse them (verified: from_bytes rc=-2 on a patched amount), so such a
    // PSBT must never reach the verifier — otherwise send+change could wrap
    // uint64 and sneak past the outputs-exceed-inputs check. Patch a valid
    // PSBT's LE64 amount to near-2^64 and require load to reject the bytes.
    // (kiss_psbt.c ALSO caps per-amount at MAX_MONEY as defense-in-depth.)
    pl = mk_val_psbt(100000, 60000, 38000, 1, pb, sizeof pb);
    {
        const uint8_t old[8] = {0x60, 0xEA, 0, 0, 0, 0, 0, 0};        // 60000 LE
        const uint8_t evil[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        int patched = 0;
        for (size_t i = 0; i + 8 <= pl; i++)
            if (memcmp(pb + i, old, 8) == 0) { memcpy(pb + i, evil, 8); patched = 1; break; }
        chkb("absurd-out amount patched", patched);
        chkb("absurd-out bytes rejected", kiss_psbt_load(pb, pl, &sum) != 0);
    }
    kiss_psbt_free();

    // ---- receive reuse guard (kiss_usage) ----
    {
        uint8_t fp[4] = {0xEC, 0x5A, 0x45, 0x95};
    // ---- payee memory: has this wallet paid this destination before? -------
    // Recognition only, and it has to be per WALLET: the whole point of the
    // salt being derived from the master key is that two wallets on one device
    // produce unrelated ids for the same payee, so a decoy cannot be used to
    // ask what the passphrase wallet pays.
    {
        const char *A = "bc1qzyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3h8ffkz";
        const char *B = "bc1q8c6fshw2dlwun7ekn9qwf37cu2rn755upcp6el";
        // Pin the wallet explicitly rather than inheriting whatever session the
        // tests above left open: every assertion below is about WHICH wallet is
        // asking, so the baseline cannot be "the previous one".
        kiss_session_close();
        chki("payee: base session opens", kiss_session_open(""), 0);
        kiss_payee_wipe();
        chkb("payee: fresh wallet recognises nothing", !kiss_payee_seen(A));
        kiss_payee_mark(A);
        chkb("payee: marked address is recognised", kiss_payee_seen(A));
        chkb("payee: a different address is not", !kiss_payee_seen(B));
        // Marking twice is not an error and not a second entry: the question is
        // "before", not "how often".
        kiss_payee_mark(A);
        chkb("payee: marking twice still recognises", kiss_payee_seen(A));
        // The empty string is what an SP output with no address would hand us.
        chkb("payee: nothing is never recognised", !kiss_payee_seen(""));

        // A DIFFERENT WALLET. Same device, same destination, and it must know
        // nothing -- this is the property that keeps a decoy from being an
        // oracle about the wallet behind the passphrase.
        kiss_session_close();
        chki("payee: second session opens", kiss_session_open("payee-test-pp"), 0);
        chkb("payee: another wallet does not recognise it", !kiss_payee_seen(A));
        kiss_payee_mark(A);
        chkb("payee: ...and marks its own", kiss_payee_seen(A));
        // Locking DROPS it, and that is the shipped behaviour rather than an
        // oversight: persistence is gated on encrypted flash exactly as the
        // receive guard is, and until that lands a list of payment
        // relationships does not belong in plaintext NVS. So the memory is
        // session scoped, and this asserts the loss rather than leaving it to
        // be discovered as a bug.
        kiss_session_close();
        chki("payee: first session reopens", kiss_session_open(""), 0);
        chkb("payee: locking drops the memory (no encrypted flash)",
             !kiss_payee_seen(A));

        // No session, no answer. Never a crash and never a true.
        kiss_session_close();
        chkb("payee: closed session recognises nothing", !kiss_payee_seen(A));
        kiss_payee_mark(A);                       // must not crash either
        chki("payee: session reopens after the test", kiss_session_open(""), 0);
        chkb("payee: a mark with no session was not kept", !kiss_payee_seen(A));

        // The id is LENGTH FRAMED, and a destination too long to key is refused
        // rather than cut. The preimage used to clamp dest at 128 bytes, so any
        // two destinations sharing a 128 byte prefix became one id -- "paid
        // before" about an address never paid, which is the single wrong answer
        // this screen has to give. It was unreachable from the sign path, whose
        // addr[120] cannot get there, and that is exactly the kind of guarantee
        // that does not survive its next caller.
        kiss_payee_wipe();
        {
            char long_a[201], long_b[201];
            memset(long_a, 'a', 200); long_a[200] = 0;
            memcpy(long_b, long_a, sizeof long_b);
            long_b[150] = 'b';                  // differs only PAST the old clamp
            chkb("payee: over-long destination is not keyed", !kiss_payee_seen(long_a));
            kiss_payee_mark(long_a);
            chkb("payee: over-long destination is not marked", !kiss_payee_seen(long_a));
            chkb("payee: over-long twins are not confused", !kiss_payee_seen(long_b));

            // The boundary: 128 bytes is the longest this keys, and one more is
            // refused rather than folded back onto it.
            char at_cap[129], over[130];
            memset(at_cap, 'c', 128); at_cap[128] = 0;
            memset(over, 'c', 129);   over[129]   = 0;
            kiss_payee_mark(at_cap);
            chkb("payee: a 128 byte destination is keyed", kiss_payee_seen(at_cap));
            chkb("payee: 129 bytes is refused, not clamped", !kiss_payee_seen(over));

            // And a short destination that is a prefix of another is a different
            // payee. That one held before the framing and is pinned here so it
            // keeps holding if the preimage is ever rearranged again.
            char longer[64];
            snprintf(longer, sizeof longer, "%sx", A);
            kiss_payee_mark(A);
            chkb("payee: marking the short one recognises it", kiss_payee_seen(A));
            chkb("payee: a prefix is not the same payee", !kiss_payee_seen(longer));
        }
        kiss_payee_wipe();
    }

        kiss_usage_wipe();
        chki("usage fresh -> -1", kiss_usage_high(fp, 0, WSCRIPT_NATIVE), -1);
        kiss_usage_mark(fp, 0, WSCRIPT_NATIVE, 3);
        chki("usage marks 3", kiss_usage_high(fp, 0, WSCRIPT_NATIVE), 3);
        kiss_usage_mark(fp, 0, WSCRIPT_NATIVE, 1);         // lower: ignored
        chki("usage monotonic", kiss_usage_high(fp, 0, WSCRIPT_NATIVE), 3);
        kiss_usage_mark(fp, 0, WSCRIPT_NATIVE, 7);
        chki("usage advances to 7", kiss_usage_high(fp, 0, WSCRIPT_NATIVE), 7);
        chki("usage isolates network", kiss_usage_high(fp, 1, WSCRIPT_NATIVE), -1);
        chki("usage isolates type", kiss_usage_high(fp, 0, WSCRIPT_LEGACY), -1);
        uint8_t fp2[4] = {0x11, 0x22, 0x33, 0x44};
        chki("usage isolates wallet", kiss_usage_high(fp2, 0, WSCRIPT_NATIVE), -1);
        kiss_usage_wipe();
        chki("usage wipe clears", kiss_usage_high(fp, 0, WSCRIPT_NATIVE), -1);

        // ---- the history switch (kiss_persist_*) -------------------------
        // Host flash_encrypted() is 0, so everything here is the session RAM
        // level plus the wipe the switch fires; the NVS half is device only.
        const char *HA = "bc1qzyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3h8ffkz";
        chki("persist: default is on", kiss_persist_enabled(), 1);
        kiss_session_close();
        chki("persist: payee session for the switch", kiss_session_open(""), 0);
        kiss_usage_mark(fp, 0, WSCRIPT_NATIVE, 5);
        kiss_payee_mark(HA);
        kiss_persist_apply(0);
        chki("persist: off is off", kiss_persist_enabled(), 0);
        chki("persist: switch-off wiped the guard",
             kiss_usage_high(fp, 0, WSCRIPT_NATIVE), -1);
        chkb("persist: switch-off wiped the payees", !kiss_payee_seen(HA));
        // OFF is session scoped, not dead: new marks still answer until lock.
        kiss_usage_mark(fp, 0, WSCRIPT_NATIVE, 2);
        chki("persist: off still guards this session",
             kiss_usage_high(fp, 0, WSCRIPT_NATIVE), 2);
        kiss_payee_mark(HA);
        chkb("persist: off still recognises this session", kiss_payee_seen(HA));
        kiss_persist_apply(1);
        chki("persist: back on", kiss_persist_enabled(), 1);
        chki("persist: what survived the off session is still here",
             kiss_usage_high(fp, 0, WSCRIPT_NATIVE), 2);
        kiss_usage_wipe();
        kiss_payee_wipe();
        // The session opened above stays open: it is the same "" wallet the
        // payee block left open, which is what the tests below inherit.
    }

    // an output the device can't render as an address = a destination the user
    // can't verify = refuse to sign (STOP, not caution)
    pl = mk_psbt(MUT_OPRETURN, pb, sizeof pb);
    chki("opreturn load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("nonstandard output STOP", sum.status, WPSBT_STOP);
    chkb("nonstandard reason says nonstandard", strstr(sum.reason, "nonstandard") != NULL);
    chkb("nonstandard sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    // A hardened change index. The key is genuinely this wallet's and derives
    // from the private master without complaint, so re-derivation alone cannot
    // catch it -- but the descriptor this device exports is an xpub, and no
    // xpub can ever derive a hardened child. Change sent there is provably ours
    // and permanently invisible to every watch-only wallet the owner has.
    pl = mk_psbt(MUT_HARD_IDX, pb, sizeof pb);
    chki("hardened change index load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("hardened change index STOP", sum.status, WPSBT_STOP);
    chkb("hardened change index sign refused",
         kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    // Self-consolidation: every output is change, so send_sats is 0. The
    // fee-share test used to be skipped outright in that case, leaving a 35%
    // fee judged only by its sat/vB rate -- which at this size passes. The
    // share is measured against the coins being consolidated now.
    pl = mk_psbt(MUT_CONSOLID, pb, sizeof pb);
    chki("consolidation load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("consolidation has no send", (int)sum.send_sats, 0);
    chkb("consolidation rate alone would not have fired",
         sum.fee_rate_x10 <= WPSBT_HIGH_RATE_X10);
    chki("consolidation high fee CAUTION", sum.status, WPSBT_CAUTION);
    chkb("consolidation flags the fee",
         (sum.caution_flags & WPSBT_C_HIGHFEE) != 0);
    // The caution row prints the share only when this says the share fired,
    // and the rate otherwise -- so here it must say so, or the row pairs HIGH
    // FEE with the rate that just passed.
    chkb("consolidation row names the share, not the rate",
         wpsbt_fee_share_high(&sum));
    // The two halves of the wallet, told apart. out0 pays one of our own
    // RECEIVE addresses and out1 is real change, and both are ours -- which is
    // why the sign screen called both of them CHANGE until the branch was
    // carried. The labels differ now, so the fixture that produces them is
    // worth asserting in both directions.
    chkb("consolidation out0 is ours on the receive branch",
         sum.outs[0].is_change && sum.outs[0].branch == 0);
    chkb("consolidation out1 is ours on the change branch",
         sum.outs[1].is_change && sum.outs[1].branch == 1);
    kiss_psbt_free();

    chkb("garbage refuses to load", kiss_psbt_load((const uint8_t *)"nope", 4, &sum) != 0);
    kiss_psbt_free();

    pl = mk_psbt(MUT_NONE, pb, sizeof pb);
    test_sign_refused_when_selftest_fails(pb, pl);
    test_session_fingerprint();
    test_lock_drops_psbt(pb, pl);
    fails += test_psbt_attacks();
    fails += test_psbt_export();

    kiss_session_close();
    if (kiss_session_address(0, 0, addr, sizeof addr) != 0) {
        printf("PASS: closed session refuses to derive\n");
    } else {
        printf("FAIL: session still derives after close\n");
        fails++;
    }
    pl = mk_psbt(MUT_NONE, pb, sizeof pb);
    chkb("closed session refuses PSBT", kiss_psbt_load(pb, pl, &sum) != 0);

    // step 6: QR transport (pure data layer, session not needed)
    fails += test_qr_transport(pb, pl);

    // ---- testnet mode: same seed, coin 1h, tb1, tpub, wrong-network STOP ----
    kiss_set_network(1);
    chki("testnet mode reads back", kiss_testnet(), 1);
    chki("testnet session open", kiss_session_open(""), 0);
    chki("testnet addr rc", kiss_session_address(0, 0, addr, sizeof addr), 0);
    // independent derivation (fixture keys, coin 1h) must agree with the wallet
    {
        char *ta = NULL;
        chkb("fixture tn addr derives",
             wally_bip32_key_to_addr_segwit(&t_k00t, "tb", 0, &ta) == WALLY_OK);
        if (ta) { chk("m/84h/1h/0h/0/0 vs fixture", addr, ta); wally_free_string(ta); }
    }
    chk("m/84h/1h/0h/0/0 (published vector)", addr,
        "tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl");
    {
        char desc[240];
        chki("testnet descriptor rc", kiss_session_descriptor(desc, sizeof desc), 0);
        chkb("testnet descriptor path 84h/1h/0h", strstr(desc, "/84h/1h/0h]") != NULL);
        chkb("testnet descriptor tpub", strstr(desc, "]tpub") != NULL);
    }

    // a mainnet PSBT must be blocked while in testnet mode, loudly
    pl = mk_psbt(MUT_NONE, pb, sizeof pb);
    chki("mainnet psbt on testnet load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("mainnet psbt on testnet STOP", sum.status, WPSBT_STOP);
    chkb("wrong-network reason", strstr(sum.reason, "network") != NULL);
    chkb("summary flags testnet", sum.testnet);
    chkb("wrong-network sign refused", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    // a native testnet PSBT verifies READY with tb1 addresses and signs
    pl = mk_psbt(MUT_TESTNET, pb, sizeof pb);
    chki("testnet psbt load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("testnet psbt READY", sum.status, WPSBT_READY);
    chkb("testnet out0 addr is tb1", strncmp(sum.outs[0].addr, "tb1", 3) == 0);
    chkb("testnet change re-derived", sum.outs[1].is_change);
    chkb("testnet change addr is tb1", strncmp(sum.outs[1].addr, "tb1", 3) == 0);
    chki("testnet sign rc", kiss_psbt_sign(sb, sizeof sb, &sw), 0);
    kiss_psbt_free();

    // and the testnet PSBT is blocked back on mainnet (no state leaks either way)
    kiss_set_network(0);
    chki("mainnet mode reads back", kiss_testnet(), 0);
    chki("mainnet addr again rc", kiss_session_address(0, 0, addr, sizeof addr), 0);
    chk("m/84h/0h/0h/0/0 again", addr, "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu");
    pl = mk_psbt(MUT_TESTNET, pb, sizeof pb);
    chki("testnet psbt on mainnet load rc", kiss_psbt_load(pb, pl, &sum), 0);
    chki("testnet psbt on mainnet STOP", sum.status, WPSBT_STOP);
    chkb("wrong-network reason (mainnet side)", strstr(sum.reason, "network") != NULL);
    kiss_psbt_free();
    pl = mk_psbt(MUT_NONE, pb, sizeof pb);
    chki("mainnet psbt READY again", kiss_psbt_load(pb, pl, &sum), 0);
    chki("mainnet psbt status again", sum.status, WPSBT_READY);
    kiss_psbt_free();

    // step 8: silent payments (needs the open session; flips network itself
    // and returns in mainnet mode, matching the sweep below)
    fails += test_sp();

    // ---- address types: legacy (BIP44), nested (BIP49), native (BIP84) ----
    test_one_script(WSCRIPT_NATIVE, 84, "native", "bc1", "wpkh(",    "zpub");
    test_one_script(WSCRIPT_NESTED, 49, "nested", "3",   "sh(wpkh(", "ypub");
    test_one_script(WSCRIPT_LEGACY, 44, "legacy", "1",   "pkh(",     "xpub");

    // ---- the signer is TYPE-AGNOSTIC: it signs whatever script type the PSBT's
    // own input paths declare, regardless of the ADDRESS TYPE selected (that
    // setting only governs Receive/Export). No pre-matching a type to sign.
    {
        struct { int script; uint32_t purpose; const char *name; } cs[3] = {
            {WSCRIPT_NATIVE, 84, "native"}, {WSCRIPT_NESTED, 49, "nested"}, {WSCRIPT_LEGACY, 44, "legacy"},
        };
        uint8_t pb2[4096]; wpsbt_summary_t sm; char nm[80];
        kiss_set_network(0);
        for (int a = 0; a < 3; a++)          // a = the PSBT's actual input type
          for (int b = 0; b < 3; b++) {      // b = the (possibly different) selected type
            size_t pl2 = mk_typed_psbt(cs[a].script, cs[a].purpose, 0, pb2, sizeof pb2);
            kiss_set_script(cs[b].script);
            snprintf(nm, sizeof nm, "%s psbt signs while %s selected", cs[a].name, cs[b].name);
            chki(nm, kiss_psbt_load(pb2, pl2, &sm), 0);
            chki(nm, sm.status, WPSBT_READY);
            snprintf(nm, sizeof nm, "%s psbt detected purpose %u", cs[a].name, cs[a].purpose);
            chki(nm, sm.purpose, cs[a].purpose);   // UI shows the PSBT's own type
            kiss_psbt_free();
        }
        // network guard still holds: a mainnet-coin PSBT is refused on testnet
        size_t pl3 = mk_typed_psbt(WSCRIPT_NATIVE, 84, 0, pb2, sizeof pb2);  // coin 0h
        kiss_set_network(1);
        chki("mainnet psbt loads on testnet", kiss_psbt_load(pb2, pl3, &sm), 0);
        chki("mainnet psbt STOPs on testnet (wrong network)", sm.status, WPSBT_STOP);
        kiss_psbt_free();
        kiss_set_network(0);

        // LEGACY input carrying only a witness_utxo: the legacy sighash does
        // NOT commit to amounts, so a witness_utxo amount is exactly the
        // fake-fee lie the full-prev-tx requirement exists to block -> STOP
        {
            struct ext_key kin2, kchg2;
            derive5(44, 0, 0, &kin2);
            derive5(44, 1, 0, &kchg2);
            uint8_t in_spk[25], chg_spk[25];
            size_t in_len = 0, chg_len = 0;
            build_spk(WSCRIPT_LEGACY, kin2.pub_key, in_spk, &in_len);
            build_spk(WSCRIPT_LEGACY, kchg2.pub_key, chg_spk, &chg_len);
            uint8_t ext2[22] = {0x00, 0x14};
            memset(ext2 + 2, 0x11, 20);
            uint8_t txid2[32]; memset(txid2, 0xAA, 32);
            struct wally_tx *t2 = NULL;
            wally_tx_init_alloc(2, 0, 1, 2, &t2);
            wally_tx_add_raw_input(t2, txid2, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
            wally_tx_add_raw_output(t2, 60000, ext2, 22, 0);
            wally_tx_add_raw_output(t2, 39000, chg_spk, chg_len, 0);
            struct wally_psbt *p2 = NULL;
            wally_psbt_init_alloc(0, 1, 2, 1, 0, &p2);
            wally_psbt_set_global_tx(p2, t2);
            struct wally_tx_output *u2 = NULL;      // witness_utxo on a LEGACY input
            wally_tx_output_init_alloc(100000, in_spk, in_len, &u2);
            wally_psbt_set_input_witness_utxo(p2, 0, u2);
            wally_tx_output_free(u2);
            const uint32_t pi2[5] = {H + 44, H, H, 0, 0}, pc2[5] = {H + 44, H, H, 1, 0};
            struct wally_map *m2 = NULL;
            wally_map_keypath_public_key_init_alloc(1, &m2);
            wally_map_keypath_add(m2, kin2.pub_key, 33, t_fp, 4, pi2, 5);
            wally_psbt_set_input_keypaths(p2, 0, m2);
            wally_map_free(m2); m2 = NULL;
            wally_map_keypath_public_key_init_alloc(1, &m2);
            wally_map_keypath_add(m2, kchg2.pub_key, 33, t_fp, 4, pc2, 5);
            wally_psbt_set_output_keypaths(p2, 1, m2);
            wally_map_free(m2);
            size_t wl2 = 0;
            wally_psbt_to_bytes(p2, 0, pb2, sizeof pb2, &wl2);
            wally_psbt_free(p2);
            wally_tx_free(t2);
            wally_bzero(&kin2, sizeof kin2);
            wally_bzero(&kchg2, sizeof kchg2);
            chkb("legacy witness-only builds", wl2 > 0);
            chki("legacy witness-only load rc", kiss_psbt_load(pb2, wl2, &sm), 0);
            chki("legacy witness-only STOP", sm.status, WPSBT_STOP);
            chkb("legacy witness-only reason says previous",
                 strstr(sm.reason, "previous") != NULL);
            kiss_psbt_free();
        }

        // MIXED input types (1 native + 1 legacy) in one PSBT: legit (e.g. a
        // consolidation), must verify READY, report purpose 0 (mixed), and the
        // fee estimate must count each input at its own type's weight
        size_t plm = mk_mixed_psbt(pb2, sizeof pb2);
        chkb("mixed psbt builds", plm > 0);
        chki("mixed psbt load rc", kiss_psbt_load(pb2, plm, &sm), 0);
        // READY: the legacy input carries its previous transaction and is
        // proven, the native one carries only a witness_utxo. ONE claimed
        // amount beside proven ones cannot be lied about: its only valid
        // signature comes from a session where it was true, and that session
        // showed the real fee. So no unverified-amounts row here.
        chki("mixed psbt READY", sm.status, WPSBT_READY);
        chkb("mixed psbt no unverified row",
             (sm.caution_flags & WPSBT_C_UNVERIFIED_AMT) == 0);
        chki("mixed psbt one unproven", (int)sm.n_unproven_in, 1);
        chki("mixed psbt purpose 0 (mixed)", sm.purpose, 0);
        chki("mixed psbt n_in", sm.n_in, 2);
        // legacy sig ≈107 vB full weight + native witness ≈28 vB: the estimate
        // must be well ABOVE an all-native guess and below an all-legacy one
        chkb("mixed fee estimate counts per type",
             sm.est_vsize > 200 && sm.est_vsize < 400);
        kiss_psbt_free();
    }
    test_card_signing();

    // native 0/0 still equals the published BIP84 vector (no leakage)
    kiss_set_script(WSCRIPT_NATIVE);
    chki("native addr after type sweep rc", kiss_session_address(0, 0, addr, sizeof addr), 0);
    chk("m/84h/0h/0h/0/0 after sweep", addr, "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu");

    // ---- the account key is cached between derivations, so prove the cache
    // cannot outlive the session it came from. A stale one would serve the
    // PREVIOUS wallet's addresses to the next one, and since the difference
    // between the decoy and the real wallet is exactly a passphrase, that is
    // the deniability property silently inverted. The script and network
    // sweeps above already cover the other two things it keys on.
    {
        kiss_set_network(0);
        kiss_set_script(WSCRIPT_NATIVE);
        char a_plain[92], a_pass[92], a_again[92];
        chki("cache: decoy session opens", kiss_session_open(NULL), 0);
        chki("cache: decoy addr rc",
             kiss_session_address(0, 0, a_plain, sizeof a_plain), 0);
        chki("cache: passphrase session opens", kiss_session_open("kiss"), 0);
        chki("cache: passphrase addr rc",
             kiss_session_address(0, 0, a_pass, sizeof a_pass), 0);
        chkb("cache: passphrase gives a DIFFERENT address",
             strcmp(a_plain, a_pass) != 0);
        chki("cache: decoy session reopens", kiss_session_open(NULL), 0);
        chki("cache: decoy addr rc again",
             kiss_session_address(0, 0, a_again, sizeof a_again), 0);
        chk("cache: same passphrase, same address", a_again, a_plain);
        kiss_session_close();
        chkb("cache: closed session derives nothing",
             kiss_session_address(0, 0, addr, sizeof addr) != 0);
        chki("cache: reopen after close", kiss_session_open(NULL), 0);
        chki("cache: addr rc after close+reopen",
             kiss_session_address(0, 0, addr, sizeof addr), 0);
        chk("m/84h/0h/0h/0/0 after close+reopen", addr,
            "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu");
    }

    // ---- a passphrase checked against the open session is checked against
    // the WHOLE key, and the seed's own fingerprint comes out of the same read
    // of the seed. The encrypted passphrase QR puts what was typed on paper as
    // "the passphrase for these keys" under that fingerprint, and a four byte
    // fingerprint can be shared by two passphrases.
    {
        uint8_t bare[4] = {0}, got[4];
        chki("ppcheck: the seed's own fingerprint", kiss_fingerprint(NULL, bare), 0);
        chki("ppcheck: passphrase session opens", kiss_session_open("kiss"), 0);
        chkb("ppcheck: a session is live", kiss_session_live() == 1);
        memset(got, 0xEE, sizeof got);
        chki("ppcheck: the session's own passphrase passes",
             kiss_session_passphrase_check("kiss", got), 0);
        chkb("ppcheck: and names the seed, not the passphrase keys",
             memcmp(got, bare, 4) == 0);
        uint8_t sess[4] = {0};
        chki("ppcheck: session fingerprint", kiss_session_fingerprint(sess), 0);
        chkb("ppcheck: the two fingerprints differ", memcmp(sess, bare, 4) != 0);
        memset(got, 0xEE, sizeof got);
        chkb("ppcheck: a near miss is refused",
             kiss_session_passphrase_check("kisS", got) != 0);
        chkb("ppcheck: a refusal names nothing",
             (got[0] | got[1] | got[2] | got[3]) == 0);
        chkb("ppcheck: an empty passphrase is refused",
             kiss_session_passphrase_check("", got) != 0);
        chkb("ppcheck: no passphrase is refused",
             kiss_session_passphrase_check(NULL, got) != 0);
        chki("ppcheck: the check left the session as it was",
             kiss_session_fingerprint(got), 0);
        chkb("ppcheck: same keys after the check", memcmp(got, sess, 4) == 0);
        chki("ppcheck: decoy session opens", kiss_session_open(NULL), 0);
        chkb("ppcheck: another session's passphrase is refused",
             kiss_session_passphrase_check("kiss", got) != 0);
        uint32_t gen = kiss_session_generation();
        kiss_session_close();
        chkb("ppcheck: nothing is live after a lock", kiss_session_live() == 0);
        memset(got, 0xEE, sizeof got);
        chkb("ppcheck: with no session open nothing passes",
             kiss_session_passphrase_check("kiss", got) != 0
             && (got[0] | got[1] | got[2] | got[3]) == 0);
        chkb("ppcheck: a lock changes the session count",
             kiss_session_generation() != gen);
        chki("ppcheck: reopen for the rest", kiss_session_open(NULL), 0);
    }

    // ---- typed seed words checked against the open session, not against
    // whatever the storage hands over. An SD card can hold an older wallet
    // file this signer sealed, so "the typed words equal the stored words"
    // says nothing about the keys that are open, and the paper check marks
    // the open keys' fingerprint.
    {
        const char *mine = "abandon abandon abandon abandon abandon abandon "
                           "abandon abandon abandon abandon abandon about";
        const char *other = "legal winner thank year wave sausage worth "
                            "useful legal winner thank yellow";
        chki("wcheck: passphrase session opens", kiss_session_open("kiss"), 0);
        chki("wcheck: the open keys' words and passphrase pass",
             kiss_session_words_check(mine, "kiss"), 0);
        chkb("wcheck: another seed's words are refused",
             kiss_session_words_check(other, "kiss") != 0);
        chkb("wcheck: the right words with a near miss are refused",
             kiss_session_words_check(mine, "kisS") != 0);
        chkb("wcheck: the right words with no passphrase are refused",
             kiss_session_words_check(mine, NULL) != 0);
        chkb("wcheck: no words are refused",
             kiss_session_words_check(NULL, "kiss") != 0);
        chki("wcheck: decoy session opens", kiss_session_open(NULL), 0);
        chki("wcheck: the decoy's words pass with no passphrase",
             kiss_session_words_check(mine, NULL), 0);
        chki("wcheck: an empty passphrase is no passphrase",
             kiss_session_words_check(mine, ""), 0);
        chkb("wcheck: another seed's words are refused by the decoy",
             kiss_session_words_check(other, NULL) != 0);
        chkb("wcheck: a passphrase does not open the decoy",
             kiss_session_words_check(mine, "kiss") != 0);
        kiss_session_close();
        chkb("wcheck: with no session open nothing passes",
             kiss_session_words_check(mine, NULL) != 0 &&
             kiss_session_words_check(mine, "kiss") != 0);
        chki("wcheck: reopen for the rest", kiss_session_open(NULL), 0);
    }

    // optional: also emit device-test PSBT files (argv[1] = target dir, e.g. the
    // SD card). kiss-pay.psbt verifies READY + signs; kiss-stop.psbt must STOP.
    if (argc > 1) {
        char path[512];
        FILE *f;
        pl = mk_psbt(MUT_NONE, pb, sizeof pb);
        snprintf(path, sizeof path, "%s/kiss-pay.psbt", argv[1]);
        if ((f = fopen(path, "wb"))) { fwrite(pb, 1, pl, f); fclose(f); printf("wrote %s\n", path); }
        pl = mk_psbt(MUT_NO_UTXO, pb, sizeof pb);
        snprintf(path, sizeof path, "%s/kiss-stop.psbt", argv[1]);
        if ((f = fopen(path, "wb"))) { fwrite(pb, 1, pl, f); fclose(f); printf("wrote %s\n", path); }
    }

    return fails ? 1 : 0;
}
