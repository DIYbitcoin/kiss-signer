// KISS Signer — step 5: PSBT parse / safety-verify / sign (libwally only).
// Spec safety model: BLOCK (won't sign), CAUTION (user decides), READY.
// Needs an open wallet session (change re-derivation uses the session key).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WPSBT_MAX_OUTS 16   // beyond this the signer STOPs (can't fully show/verify)

typedef enum {
    WPSBT_READY   = 0,
    WPSBT_CAUTION = 1,   // signable, but the user must accept the flagged reason
    WPSBT_STOP    = 2,   // blocked: kiss_psbt_sign will refuse
} wpsbt_status_t;

// Caution reasons, accumulated so several can coexist (fee + dust + ...). The
// verify screen shows a short summary; DETAILS explains each. STOP uses `reason`
// for its single root cause and ignores these.
#define WPSBT_C_HIGHFEE      (1u << 0)   // fee is a big share of the send, or a fat rate
#define WPSBT_C_DUST_INPUT   (1u << 1)   // spending a tiny KISS-owned coin (dust-attack tell)
#define WPSBT_C_SMALL_CHANGE (1u << 2)   // change below the privacy threshold
#define WPSBT_C_DUST_CHANGE  (1u << 3)   // change below the standardness dust limit
#define WPSBT_C_MERGE_INS    (1u << 4)   // many coins spent at once (linked forever)
// Bit 5 was WPSBT_C_UNPROVEN_IN, an earlier caution for the same fault that
// WPSBT_C_UNVERIFIED_AMT now names. The bit stays retired rather than reused:
// the flag rode on the SD fixtures and the settings a device already has.
#define WPSBT_C_GAP_CHANGE   (1u << 6)   // change parked past any scanner's reach
// A silent payment paid together with another signer: some inputs are not this
// wallet's, and each signer adds a share for its own (BIP375 per input shares).
// A caution and not a status, because it is exactly what a caution is for: the
// transaction is signable, and the owner has to accept one stated fact about it
// before the slide arms. Raised on both passes of a shared send -- see
// wpsbt_summary_t.share_only for which one this is.
#define WPSBT_C_SHARED       (1u << 7)
// Two or more inputs, not all taproot, and some input amount only CLAIMED by a
// bare witness_utxo with no previous transaction behind it. The fee on the
// screen is then a number the coordinator could have lied about across two
// signing sessions (see kiss_psbt.c), so the owner must accept that before the
// slide arms, and the fee row says unverified. Sparrow over QR and BlueWallet
// both send multi-input PSBTs of this shape.
#define WPSBT_C_UNVERIFIED_AMT (1u << 8)

// Privacy threshold: coins/change under this are flagged (soft). Not a dust
// limit — that is a per-type standardness floor (see kiss_psbt.c).
#define WPSBT_PRIVACY_SATS   5000

// Merge bar: spending this many of our coins in one transaction proves to every
// observer that they share an owner, and no later behaviour undoes it. The bar
// is deliberately well above everyday coin selection. Two- and three-input
// spends are what a wallet does when no single coin covers the amount — the
// user did not choose that, so warning about it is fatigue, not information,
// and the same reasoning keeps WPSBT_HIGH_RATE_X10 high. At five the count
// stops looking like coin selection and starts looking like a decision:
// consolidating, or sweeping a wallet somewhere else. That is the case worth
// interrupting, because the coordinator can still be told to split it.
// Distinct input ADDRESSES, not inputs: see n_in_addr.
#define WPSBT_MERGE_INS      5

// Gap bar: the address index a change output has to reach before the signer
// says anything. An attacker holding only the account xpub can compute the
// address at m/../1/99999, hand it back as change, and the device will confirm
// it is genuinely ours -- because it is. The coins are not stolen and the seed
// still reaches them. What is lost is that every coordinator scans a WINDOW,
// twenty unused addresses past the last one it has seen, so change parked
// beyond that window does not appear in the balance and the owner is told
// their money is gone until somebody thinks to rescan deeply.
//
// A signer cannot know the real window: that is last_used + gap, and last_used
// lives in the coordinator. What it has is the coins being spent: one spent
// from change address 1400 is a hint the change chain was used that far. So
// the bar is this many addresses past the LOWEST index among this signer's own
// verified inputs ON THE SAME CHAIN as the output (script type and branch, the
// per-output gap_floor), and simply this many when that chain has none. An
// input with no previous transaction behind it counts as index 0: its script
// is only the coordinator's word, so it may lower a floor but never raise one. Each
// chain is scanned on its own, so a receive coin at 1400 says nothing about
// the change chain. The lowest, not the highest: one far input must not widen
// the window for the rest. It stays a hint, not proof of a scan: a coin
// someone else parked far out on that chain and that the coordinator chose
// to spend still widens it. A thousand is also what Bitcoin Core watches by
// default (its keypool), so "rescan with Core" finds anything under the bar.
//
// Counting from zero, as this did first, warned on every spend of a busy
// wallet past address 1000 (a shop burns a receive index per invoice), and a
// warning on every spend is one the owner learns to tap past.
//
// It is deliberately a CAUTION and not a STOP. Every STOP in this file is a
// coin that leaves and does not come back; this one comes back the moment
// anyone looks in the right place, and refusing it outright would hard-block
// the one owner who genuinely has spent that many times.
#define WPSBT_GAP_INDEX      1000

// High-fee-rate backstop (sat/vB * 10). Krux warns only on the fee-as-share-of
// -send (>=10%, which we match) and deliberately never thresholds sat/vB, since
// a signer can't know the going rate and a low bar just fatigues users in
// congestion. We keep a *high* backstop (300 sat/vB) purely to catch the case
// the share check misses: a large send at a fat-finger rate reads as a tiny %.
// Soft CAUTION either way; 300 stays clear of all but rare peak-day rates.
#define WPSBT_HIGH_RATE_X10  3000

typedef struct {
    char     addr[120];  // longest form: a ~117-char sp1/tsp1 silent payment address
    uint64_t sats;
    bool     is_change;  // carries OUR keypath AND the re-derived script matches
    // Which half of the wallet an OURS output landed on: 1 = the change
    // branch, 0 = a receive address. Only meaningful when is_change.
    //
    // It is carried because the screen used to say CHANGE about both. The
    // verifier accepts m/../0/i and m/../1/i alike -- correctly, a coin on
    // either is ours and re-derives -- so a spend that pays one of the
    // owner's own RECEIVE addresses, which every coordinator can build and
    // some do when sweeping, was labelled change on the one screen that
    // decides whether to sign. Change is a specific thing with its own
    // cautions in this file, and an output that is not change must not wear
    // the word.
    uint32_t branch;
    bool     is_sp;      // BIP375 silent payment output: addr shows the sp1/tsp1
                         // re-encoding of its scan+spend keys, script derived here
    // Address index of a change output, m/../<change>/<index>. Only meaningful
    // when is_change; zero otherwise. Nothing carried it until WPSBT_GAP_INDEX
    // needed it, which is exactly why no screen could show WHERE change went --
    // the amount was on the glass and the address it landed on was not.
    uint32_t index;
    // Index at which this change output is past the scan window: the lowest
    // index among our verified inputs on the same chain, plus WPSBT_GAP_INDEX.
    uint32_t gap_floor;
} wpsbt_out_t;

typedef struct {
    uint32_t n_in, n_out;
    uint64_t in_sats, send_sats, change_sats, fee_sats;
    uint32_t est_vsize;      // estimated final vsize (P2WPKH witness estimate)
    uint64_t fee_rate_x10;   // sat/vB * 10 (one decimal, no floats on device)
    bool     rbf;
    uint32_t locktime;
    // The locktime BINDS: nonzero, and some input leaves its sequence short of
    // 0xFFFFFFFF, which is what makes a node enforce it. Then the transaction
    // cannot be broadcast before the block it names, and every amount on the
    // screen is silent about that.
    //
    // A fact and never a caution, which is the whole reason it is a bool here
    // and not a WPSBT_C_ bit. A signer is offline and cannot know the chain
    // tip, so it cannot tell a coordinator's ordinary anti-fee-sniping
    // locktime -- roughly the current height, on nearly every spend Core and
    // Sparrow build -- from a lock set months out. Warning about the pair
    // would warn about almost every real transaction, which is the fatigue the
    // fee-rate and RBF thresholds in this file already refuse to spend. So the
    // screen STATES the block and lets the owner, who does know roughly where
    // the chain is, decide whether it is near.
    bool     lock_binds;
    // BIP68 relative locks, counted over EVERY input, not the WPSBT_MAX_INS
    // the DETAILS page lists. Each one is a minimum AGE for the coin that
    // input spends, not a delay starting now: an offline signer cannot see
    // the chain, so the coin may already be old enough. Any such input is a
    // STOP: no coordinator a single-sig owner uses sets one, and a refusal
    // cannot be hidden behind the locktime badge or squeezed off the screen.
    uint32_t n_rel_lock;     // inputs whose sequence asks for an age
    uint32_t rel_blocks_max; // largest age asked in blocks (0 = none)
    uint32_t rel_secs_max;   // largest age asked in seconds (0 = none)
    uint32_t n_unknown;     // unknown/proprietary PSBT fields (global+in+out)
    uint32_t n_sp;           // silent payment outputs among outs[]
    uint32_t n_sp_in;        // BIP376 inputs that spend a received silent payment
    uint32_t n_unproven_in;  // inputs whose amount came from a bare witness_utxo
    // ---- a shared send: part of the inputs are another signer's ----
    // How the amounts read then, which is as plainly as the signer can stand
    // behind them:
    //   - in_sats is EVERY input and fee_sats is all inputs less all outputs,
    //     so the review still shows one transaction that adds up;
    //   - own_in_sats is the part of in_sats this signer's own inputs carry,
    //     and own_in_sats less change_sats is what leaves these keys. Both
    //     terms are proven from this seed, never from the other side's word;
    //   - an output is change only when it re-derives from THIS seed. The
    //     other wallet's change is an ordinary output: it is shown with its
    //     address and counted in send_sats, because nothing here can prove
    //     whose it is.
    // With no foreign input n_foreign_in is 0 and own_in_sats equals in_sats.
    uint32_t n_foreign_in;   // inputs that are another signer's (never signed here)
    uint64_t own_in_sats;    // what this signer's own inputs carry
    // The pass of a shared send that only ADDS this signer's shares. Another
    // signer's share is still missing, so the silent payment output has no
    // script, no transaction exists yet and nothing can be signed:
    // kiss_psbt_sign refuses and kiss_psbt_share hands back the PSBT with the
    // shares in it. The payment comes back for a second pass to be signed.
    bool     share_only;
    // Distinct scriptPubKeys among the inputs, which is the real size of a
    // consolidation. Two coins sitting on ONE address are already public proof
    // of a single owner, so joining them tells the chain nothing it did not
    // already have -- counting coins called that a privacy loss and it is not
    // one. This is what WPSBT_C_MERGE_INS is raised on and what the caution
    // states. Silent-payment inputs are not counted: they carry no address of
    // ours to reuse.
    uint32_t n_in_addr;
    bool     testnet;        // network this summary was verified under
    // Which test network the SCREEN names. The check above is the boolean --
    // a signet transaction and a testnet one are byte-identical here -- so
    // this is a label carried alongside the verdict, never part of it.
    uint8_t  net;            // KISS_NET_*
    uint32_t purpose;        // detected input type: 44/49/84, or 0 = mixed types
    wpsbt_status_t status;
    uint16_t caution_flags;  // WPSBT_C_* bitset (all triggered cautions)
    char     reason[64];     // STOP root cause, or the first caution ("" when READY)
    // Both sides of the compare that failed. "input is not this wallet's" is a
    // 4-byte memcmp (our_keypath) and it cannot say WHICH four bytes failed --
    // so a coordinator that displays the right master fingerprint but writes a
    // different one into the input derivation is indistinguishable from a coin
    // that genuinely belongs to someone else. That happens for real: importing
    // a bare zpub instead of the full descriptor leaves the coordinator without
    // the true origin, so it invents one.
    //
    // These went to the log in kiss_sign.c and nowhere else, on the reading
    // that an ambiguous diff is worse than none. That was backwards. The DIFF
    // is not ambiguous -- these eight characters are not those eight
    // characters, and that is a fact the owner can check against their own
    // paper. What is ambiguous is which of the two causes produced it, and a
    // refusal screen that states both is strictly more than one that states
    // neither: on this signer the likelier cause by far is that the owner is
    // in the wrong keys, which is a thing they can walk out of, and the screen
    // used to end the conversation there. The sign screen draws them now, and
    // the log line stays.
    uint8_t  our_fp[4];      // this device's master fingerprint
    uint8_t  in0_fp[4];      // first keypath fingerprint on input 0 (zero if none)
    uint32_t in0_keypaths;   // how many keypath entries input 0 carried at all
    wpsbt_out_t outs[WPSBT_MAX_OUTS];
} wpsbt_summary_t;

// Nothing leaves the wallet: every output is ours, a zero-sat data output at
// most. The fee is then a share of the inputs, and the screens say so.
static inline bool wpsbt_fee_on_inputs(const wpsbt_summary_t *s)
{
    return s->send_sats == 0;
}

// What the fee is a share OF: the payment, or the inputs when nothing is sent.
static inline uint64_t wpsbt_fee_base(const wpsbt_summary_t *s)
{
    return wpsbt_fee_on_inputs(s) ? s->in_sats : s->send_sats;
}

// The share half of WPSBT_C_HIGHFEE: a fee of a tenth or more of that base.
// One definition for the verifier that raises the caution and the screen that
// says which test raised it. The screen once kept its own copy, and when the
// verifier learned to measure a send to self against its inputs the copy did
// not: a 59% fee on a 3 kB data transaction read "high fee  1.9 sat/vB".
static inline bool wpsbt_fee_share_high(const wpsbt_summary_t *s)
{
    uint64_t base = wpsbt_fee_base(s);
    return base > 0 && s->fee_sats * 10 >= base;
}

// The fee rate, sat/vB times ten, in 64 bits. It was 32, and a fee of 2^32 x
// vsize / 10 sats (472 BTC at 110 vB) wrapped it to a small number that the
// WPSBT_HIGH_RATE_X10 backstop then passed. 64 bits cannot wrap here: the fee
// is at most in_sats, a few dozen amounts each capped at MAX_MONEY, so fee x 10
// stays under 2^62. No size means no rate, which is zero.
static inline uint64_t wpsbt_rate_x10(uint64_t fee_sats, uint32_t vsize)
{
    return vsize ? fee_sats * 10 / vsize : 0;
}

// BIP68: what one input's sequence asks of the coin it spends. Live only on
// a version 2 or later transaction with the disable bit (31) clear; bit 22
// picks units of 512 seconds over blocks, and the age is the low 16 bits. An
// age of zero asks for nothing. *age is blocks, or seconds for TIME.
enum { WPSBT_REL_NONE = 0, WPSBT_REL_BLOCKS = 1, WPSBT_REL_TIME = 2 };
static inline int wpsbt_rel_lock(uint32_t tx_version, uint32_t seq, uint32_t *age)
{
    *age = 0;
    if (tx_version < 2 || (seq & (1u << 31)) || (seq & 0xFFFFu) == 0)
        return WPSBT_REL_NONE;
    if (seq & (1u << 22)) {
        *age = (seq & 0xFFFFu) * 512u;
        return WPSBT_REL_TIME;
    }
    *age = seq & 0xFFFFu;
    return WPSBT_REL_BLOCKS;
}

// An absolute locktime below 500,000,000 is a block height; from there up it
// is a Unix time in seconds, which a node compares against the median time of
// the last eleven blocks (BIP113). The screen said BLOCK 1730000000 for a lock
// set as a date, which no owner can place.
#define WPSBT_LOCK_TIME_MIN 500000000u
static inline bool wpsbt_lock_is_time(uint32_t locktime)
{
    return locktime >= WPSBT_LOCK_TIME_MIN;
}

// Seconds since 1970 as a UTC calendar date and clock, without the C library's
// time zone state. Days to civil date is Howard Hinnant's civil_from_days,
// exact over the whole uint32 range (it ends 2106-02-07 06:28:15).
static inline void wpsbt_utc(uint32_t secs, unsigned *y, unsigned *mo,
                             unsigned *d, unsigned *h, unsigned *mi)
{
    const uint32_t z = secs / 86400u + 719468u;
    const uint32_t era = z / 146097u, doe = z - era * 146097u;
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    const uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
    *y = yoe + era * 400u + (m <= 2u);
    *mo = m;
    *d = doy - (153u * mp + 2u) / 5u + 1u;
    *h = secs % 86400u / 3600u;
    *mi = secs % 3600u / 60u;
}

// ---- DETAILS page data (read on demand from the held PSBT) ----
#define WPSBT_MAX_INS 16

typedef struct {
    char     txid[65];       // previous txid, display (big-endian) hex
    uint32_t vout;
    uint64_t sats;
    uint32_t purpose;        // 44/49/84 (verify already proved it's ours), 352 = SP spend
    uint32_t change, index;  // our derivation tail m/../<change>/<index>
    bool     is_sp;          // BIP376: spends a received silent-payment (P2TR) coin
    bool     foreign;        // shared send: another signer's input, no path of ours
    bool     proven;         // sats came from a previous tx that hashes to the outpoint
    uint8_t  rel_kind;       // WPSBT_REL_*: the BIP68 age this input asks for
    uint32_t rel_age;        // blocks, or seconds for WPSBT_REL_TIME
} wpsbt_in_t;

typedef struct {
    char     txid[65];       // txid of the tx being signed, display hex. Empty on
                             // a share only pass: the silent payment output has
                             // no script yet, so the transaction has no id
    bool     txid_final;     // native SegWit/taproot only: finalization preserves txid
    uint32_t version;
    uint32_t locktime;
    uint32_t n_in;           // entries filled in ins[] (capped at WPSBT_MAX_INS)
    uint32_t n_total;        // real input count; > n_in means ins[] is partial
    wpsbt_in_t ins[WPSBT_MAX_INS];
} wpsbt_details_t;

// Fill *d from the currently loaded PSBT. 0 on success; nonzero if none
// held or the verifier said STOP (a refused tx gets no details page).
int kiss_psbt_details(wpsbt_details_t *d);

// True while a transaction is parsed in RAM. Every reader above refuses
// without a session; this says whether the bytes are still there at all.
bool kiss_psbt_held(void);

// Parse + verify. Returns 0 and fills *s even when s->status == WPSBT_STOP
// (the UI must say WHY); nonzero only if the bytes aren't a valid PSBT or no
// session is open. Holds the parsed PSBT internally for kiss_psbt_sign.
int kiss_psbt_load(const uint8_t *bytes, size_t len, wpsbt_summary_t *s);

// Sign the loaded PSBT with the session key, serialize into out.
// Refuses (nonzero) if nothing loaded, status is STOP, or session closed, and
// if any input ends up without a signature of ours that verifies. In a shared
// send that means every input of OURS: another signer's inputs are never
// signed here and must come out exactly as they went in. Always refuses a
// share only pass (wpsbt_summary_t.share_only).
int kiss_psbt_sign(uint8_t *out, size_t out_len, size_t *written);

// The other exit, for a share only pass and nothing else: serialize the loaded
// PSBT with this signer's per input shares and proofs in it, and no signature
// of ours. The silent payment output goes out the way it came in, with
// PSBT_OUT_SCRIPT absent. Releasing a share is asked of the owner the same way
// a signature is, so call this where kiss_psbt_sign would have been called.
// Nonzero when the loaded PSBT is not a share only pass.
int kiss_psbt_share(uint8_t *out, size_t out_len, size_t *written);

// The copy of a signed PSBT that goes out by QR. The full signed PSBT stays
// the device's record (the card write, the fingerprint, the retry screen);
// this drops only what the coordinator already holds and no finalizer reads,
// so the code on screen has fewer frames:
//   - every BIP32 derivation, on inputs and outputs, and the global xpubs;
//   - a segwit input's full previous transaction, when the input also
//     carries its witness_utxo (amount and script, which BIP143 signs).
// Kept: signatures, witness_utxo, redeem and witness scripts, sighash types,
// every PSBTv2 field, and a legacy input's previous transaction (the only
// place its script lives). A PSBT carrying anything this file does not
// recognise -- in practice the silent payment fields -- is copied whole, and
// so is every PSBTv2, which a coordinator may finalize without combining.
// 0 with the copy in out; nonzero means the caller sends the full PSBT, which
// is also what a share only pass gets: its silent payment output has no script
// yet, so there is nothing here to trim and it goes out as kiss_psbt_share
// wrote it.
int kiss_psbt_export_copy(const uint8_t *signed_psbt, size_t len,
                          uint8_t *out, size_t cap, size_t *written);

// First 8 lower-case hex of sha256 over every input's signature bytes,
// concatenated in input order (ECDSA partial sigs = DER+sighash; taproot key
// sig = the 64/65-byte 0x13 field). Writes 8 chars + NUL to out. Signatures
// only, so it is transport- and PSBT-framing-independent: any signer that
// produced the same signatures yields the same fingerprint. Nonzero on a parse
// failure or a PSBT carrying no signatures.
int kiss_psbt_sig_fingerprint(const uint8_t *signed_psbt, size_t len,
                                char out[9]);

// Drop the held PSBT (call when leaving the sign flow).
void kiss_psbt_free(void);

// The path rule every input of ours is held to, for the message signer:
// m/<44|49|84>h/<coin of this network>h/0h/<0|1>/<index, not hardened>.
// The purpose (44, 49 or 84), or 0 when the path is not one of ours here.
uint32_t kiss_psbt_path_purpose(const uint32_t *path, size_t len);
// 1 when the same path would be ours on the other network's coin.
int kiss_psbt_path_other_network(const uint32_t *path, size_t len);

#ifdef KISS_PSBT_TEST_HOOKS
// Test builds only (sim/build_test.sh): the PSBT the load gate admitted, so a
// test can bend it AFTER that gate and show signing holds its own line.
struct wally_psbt;
struct wally_psbt *kiss_psbt_test_loaded(void);
#endif
