// Step 7: the user's own seed. The mnemonic lives in flash (NVS) on the
// device — plaintext until step 8 turns flash encryption on — and in a plain
// file for desktop tests. The passphrase is NEVER stored anywhere (that is
// the whole deniability model).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WSEED_MAX_MNEMONIC 256   // 24 words comfortably
#define WSEED_MAX_WORDS     24   // BIP39 tops out here; callers clamp to it

// ---- storage mode ----
// KEEP:    the mnemonic lives in flash/NVS. Unlock is passphrase only.
// AMNESIC: nothing is ever written. Every session is: load the seed (type the
//          words or scan a QR you made elsewhere), passphrase, sign, power off.
//          RAM is the only copy, so kiss_session_close() takes it with it and
//          a device that crosses a border holds no wallet bytes at all.
// SD:      the mnemonic is a sealed file on the card. Its device key lives in
//          encrypted NVS, so the card and this signer are both required.
#define WSEED_MODE_KEEP    0
#define WSEED_MODE_AMNESIC 1
#define WSEED_MODE_SD      2
#define WSEED_MODE_INVALID (-1)  // corrupt/unreadable metadata; never factory-fresh

// Public storage results. Existing callers may continue treating any nonzero
// value as failure; Settings uses the distinct values to say what is actionable.
#define WSEED_OK                  0
#define WSEED_ERR_INVALID        -1
#define WSEED_ERR_NO_SEED        -2
#define WSEED_ERR_SD_MISSING     -3
#define WSEED_ERR_SD_IO          -4
#define WSEED_ERR_SD_CORRUPT     -5
#define WSEED_ERR_VERIFY         -6
#define WSEED_ERR_CLEANUP        -7
#define WSEED_ERR_ROLLBACK       -8
// A result a caller must NOT answer by discarding what it staged (the other
// is WSEED_ERR_UNVERIFIED, below).
//
// Returned when a commit may have landed and cannot be shown to have:
//
//   * a KEEP save whose readback failed (WSEED_ERR_VERIFY) after the blob
//     was committed, on a first save as on a replacement
//   * the residue scrub erased the store and could not write the mnemonic back
//   * an SD publish whose closing mode read failed, so the device cannot tell
//     which wallet it boots into
//   * any failure on a retry while an earlier result already said to keep
//
// Flash or the card may now hold the new wallet, no usable wallet, or the old
// one, and the staged copy in RAM may be the last one in existence. Throwing
// it away is the loss itself rather than the report of one, so the staging
// stays (kiss_seed_must_keep) until a commit succeeds.
//
// Every OTHER nonzero result but UNVERIFIED means the write never reached the
// old wallet, or there was no old wallet, so staging is safe to drop.
#define WSEED_ERR_RECOVER        -9
// SD to SD only: the new card file is in place, but the read that proves it
// failed. The card may already hold the new wallet, so "nothing was saved"
// would be false. The staging and the previous card file are both kept, the
// way in of the replaced wallet is already forgotten, and the next commit
// only reads the card again: it succeeds once that read matches the staging,
// and only then is the previous file removed.
#define WSEED_ERR_UNVERIFIED    -10
// kiss_seed_stage refusing valid words: seed words from a seed card are
// open, or words that may already be saved are kept (BUSY), or the stored
// mode cannot be read (MODE). Invalid words are WSEED_ERR_INVALID.
#define WSEED_ERR_STAGE_BUSY    -11
#define WSEED_ERR_STAGE_MODE    -12

// Is the seed at rest actually encrypted (flash encryption burned in eFuse)?
// Only the storage NOTES need this, to tell the truth about what a chip dump
// would reveal. Host/simulator: false, since the desktop store is a plain file.
int kiss_seed_flash_encrypted(void);

// The same eFuse block, read as the three states it actually has. OFF is a
// plaintext board. ENCRYPTED is the rehearsal lane: the XTS key is burned, but
// the cable still takes a plaintext flash and nothing checks who signed the
// bootloader. LOCKED is the release burn, RELEASE-mode fuses plus secure boot,
// and the only state a signer holding real keys is meant to show calmly.
// kiss_seed_flash_encrypted() is this >= ENCRYPTED, so the two cannot disagree.
#define KISS_FLASH_OFF       0
#define KISS_FLASH_ENCRYPTED 1
#define KISS_FLASH_LOCKED    2
int kiss_seed_flash_lock_state(void);

// The staged choice if setup is mid-flight, otherwise what flash holds.
int  kiss_seed_mode(void);
// Persists the choice IMMEDIATELY. Switching TO amnesic wipes any stored seed,
// so the mode shown on screen is always the truth about what is on the device.
// Not for the setup wizard: see kiss_seed_stage_mode.
// Returns 0 only after the write/erase has been verified.
int kiss_seed_set_mode(int mode);
// Migrate an existing wallet. The destination is written, read back, validated
// and byte-compared before the source is removed. AMNESIC remains in RAM until
// kiss_session_close(). WSEED_ERR_CLEANUP means the verified destination is
// active but an old-source artifact could not be removed. WSEED_ERR_ROLLBACK
// means the original source is still active but an uncommitted destination
// artifact could not be removed.
int kiss_seed_move_to(int mode);
// The wizard's version: remember the answer, touch nothing. The wizard asks
// KEEP vs NOTHING SAVED before the new wallet exists, so applying it there
// would erase a wallet the user might still back out and keep.
// kiss_seed_commit applies it; kiss_seed_discard forgets it.
void kiss_seed_stage_mode(int mode);

// 1 if a wallet is configured. In SD mode this intentionally stays 1 while the
// card is absent/corrupt, so boot cannot mistake it for a factory-fresh device.
int kiss_seed_exists(void);

// Validate (BIP39 checksum, wordlist) and persist. 0 on success.
int kiss_seed_store(const char *mnemonic);

// Two-phase persistence for setup (P0 safety net). The wizard STAGES a
// validated mnemonic in RAM; it is only written to flash by kiss_seed_commit
// once the full setup ritual (passphrase typed twice + fingerprint recorded)
// finishes. Cancelling anywhere before commit calls kiss_seed_discard, so an
// abandoned setup leaves no half-made wallet. While staged, load/exists/session
// all see the staged mnemonic (so the fingerprint can be shown pre-commit).
int kiss_seed_stage(const char *mnemonic);   // validate + hold in RAM
// Bumped by every staging and every drop of staged words: a screen drawn from
// staged words keeps the value it saw and checks it before acting on them.
uint32_t kiss_seed_stage_gen(void);
// The staged words were typed from a paper (a typed restore, or a repair of
// one). Set by the caller after kiss_seed_stage, which clears it; dropped with
// the staging.
void kiss_seed_mark_typed(void);
bool kiss_seed_staged_typed(void);
int kiss_seed_commit(void);                  // staged RAM + mode -> flash
void kiss_seed_discard(void);                // drop the staged mnemonic + mode

// kiss_seed_commit forgets the replaced wallet's way in (the word and the
// YubiKey record). When that forget fails it still answers CLEANUP, since
// the new wallet is saved, and the forget is owed. Setup calls this once,
// before it writes the new wallet's word: it retries an owed forget and
// answers -1 if the old way in is still there, 0 otherwise. It is owed once
// only, so a later call touches nothing and cannot erase a word written since.
int kiss_seed_forget_owed(void);
// The same debt is also written to flash, so a power cut before setup reaches
// its retry does not lose it. Every seed session calls this as it opens: a
// debt left by a setup that never got that far is retried once, then
// dropped, before anything in the session can write a new word. A debt this
// boot's setup still holds is left to setup.
void kiss_seed_settle_owed(void);

// True while the staging must not be dropped: a commit may have landed
// (RECOVER, UNVERIFIED) and none has succeeded since. kiss_seed_discard does
// nothing then, and setup goes back to the screen that keeps the words.
bool kiss_seed_must_keep(void);

// True while a move is held in RAM because its storage step was not
// confirmed: the RAM copy is the wallet until the lock, and moving to any
// mode, the current one included, finishes it.
bool kiss_seed_unconfirmed(void);

// Setup only, after a commit to AMNESIC whose session then failed to open:
// the words in RAM are the only copy, so they go back to staging, kept as
// after RECOVER, instead of dying with the failed session. 0, or -1 when
// there is nothing in RAM to keep.
int kiss_seed_keep_active(void);

// Copy the stored mnemonic into out. 0 on success, nonzero if none/too small.
int kiss_seed_load(char *out, size_t out_len);

// Erase the stored seed. 0 on success (also 0 when nothing was stored).
int kiss_seed_wipe(void);

// Lock hook, called from kiss_session_close(). In AMNESIC mode the staged
// mnemonic IS the wallet, so locking has to drop it; in KEEP mode this does
// nothing (flash still holds the words, which is the point of that mode).
void kiss_seed_forget(void);

// A wallet held in RAM for one session only, read from something that keeps
// it elsewhere (a seed card). Whatever this device stores is left exactly as
// it was: load and exists answer from the temporary copy, kiss_seed_mode()
// answers AMNESIC so no metadata about it is saved, and every call that would
// write or move a wallet (set_mode, move_to, stage, commit, store) refuses
// until kiss_seed_forget() or kiss_session_close() drops it. Refused while
// setup has anything staged. 0 on success.
int  kiss_seed_open_temp(const char *mnemonic);
bool kiss_seed_temp_open(void);
// Drop the temporary wallet's words when its login is abandoned before a
// session opened on them (a session's own close does this already).
void kiss_seed_drop_temp(void);

// BIP39 checksum + wordlist validation only (nothing stored). 0 = valid.
int kiss_seed_validate(const char *mnemonic);

// 1 when a mnemonic's entropy carries no secret at all: a degenerate byte
// pattern, or a word sequence the blind draw's judge blocks (WC_F_DEGEN).
// Import and creation entry points only — kiss_seed_from_plaintext calls it,
// and the
// typed restore judges the same class for itself so the walk can render it.
//
// NEVER call this from kiss_seed_validate or kiss_seed_stage. The storage read
// back paths revalidate through both, so a gate there would refuse a seed the
// device already holds and lock the owner out of a wallet at unlock. Refusing
// to TAKE a seed and refusing to OPEN one are not the same act.
int kiss_seed_degenerate(const char *mnemonic);
// The same judgment, telling "could not judge" apart: 1 degenerate, 0 judged
// clean (or the test seed), -1 not judged (empty, or the words would not
// decode, for whatever reason). A path that TAKES words acts only on 0.
int kiss_seed_degenerate_checked(const char *mnemonic);

// THE TEST SEED: "abandon" x11 + about, allowed in every build.
//
// The degenerate gate refuses seeds carrying no secret, and it is right to --
// but it also made the device untestable against its own PSBT fixtures, which
// are all derived from that seed. One string is let through; not a relaxed
// judge, not a lower threshold. Every other degenerate set is refused exactly
// as before. See kiss_seed.c for the full reasoning.
bool kiss_seed_is_test_vector(const char *mnemonic);

// Entropy -> mnemonic words. len must be 16 (12 words) or 32 (24 words).
// 0 on success; out is NUL-terminated.
int kiss_seed_from_entropy(const uint8_t *entropy, size_t len,
                             char *out, size_t out_len);

// ---- opened backup -> words ----
// The decrypted plaintext of a KEF envelope (kiss_kef.h) -> a checksum-valid
// mnemonic. Two shapes, told apart by length:
//   * 16 or 32 raw entropy bytes -- the convention Krux writes, so either
//     device rebuilds the other's words
//   * a plain text mnemonic, which Krux can also seal
// data may contain NULs, so len is authoritative. 0 on success; out is always
// NUL-terminated and is CLEARED on any failure (never a stale half-seed).
//
int kiss_seed_from_plaintext(const char *data, size_t len, char *out, size_t out_len);

// There is no reader for a plain seed QR (SeedQR, CompactSeedQR, the words as
// text), by decision: seed words in a square any camera reads are seed words
// left within reach. They come in typed, or inside the encrypted envelope
// (kiss_kef.h), whose opened plaintext goes through the reader above.

// ---- wordlist access (RESTORE autocomplete + prove-backup quiz decoys) ----
// Up to n wordlist words starting with prefix into out[]; returns the count.
// Pointers are into the static wordlist — do not free.
int kiss_seed_suggest(const char *prefix, const char *out[], int n);

// Wordlist word by index (0..2047). 0 on success.
int kiss_seed_word(int index, const char **out);

// ---- pen slips: a seed word written as its look alike twin ----
// One slip found: word `pos` (0 based) should be list word `word`.
typedef struct { uint8_t pos; uint16_t word; } kiss_slip_t;
#define KISS_SLIP_PAGE 3   // repairs on one screen; MORE pages through the rest
// Every way to change ONE word of `mnemonic` (12 or 24 English words) to one
// of its look alike twins (kiss_lookalike.h) so the whole is checksum valid
// BIP39. A paper with one such slip on it is always mended by one of these:
// on 12 words there is one 60% of the time and two 29%. The first max go into
// out[], in word order; returns how many there are in all, -1 when the input
// is not 12 or 24 list words. SHA256 only, no key derivation.
int kiss_seed_slips(const char *mnemonic, kiss_slip_t out[], int max);
// The same search, skipping the first `skip` repairs: out[] gets repairs
// skip .. skip+max-1, and the return is still how many there are in all.
// The screens page with it, so no repair is ever out of reach.
int kiss_seed_slips_from(const char *mnemonic, int skip, kiss_slip_t out[], int max);
// How `total` repairs split into pages: as evenly as they can, at most
// KISS_SLIP_PAGE on one, so four are two and two, never three and one left
// alone on a nearly empty screen. Pages count from 0.
static inline int kiss_slip_pages(int total)
{
    return total <= 0 ? 1 : (total + KISS_SLIP_PAGE - 1) / KISS_SLIP_PAGE;
}
static inline int kiss_slip_on_page(int total, int page)
{
    const int pages = kiss_slip_pages(total);
    if (total <= 0 || page < 0 || page >= pages) return 0;
    return total / pages + (page < total % pages);
}
static inline int kiss_slip_skip(int total, int page)
{
    const int pages = kiss_slip_pages(total);
    if (page <= 0 || total <= 0) return 0;
    if (page > pages) page = pages;
    const int rem = total % pages;
    return page * (total / pages) + (page < rem ? page : rem);
}

// ---- the seed words' mistakes, found by the fingerprint under them ----
// Every set of seed words a mistake or two away from the typed ones, as
// btcrecover's seed search plans it: one seed word changed to any other list
// word, or up to two small mistakes, each a seed word written as one spelled
// like it (kiss_spelled_alike, kiss_lookalike) or two neighbours swapped.
// The checksum drops most of them for the price of a hash; each one left is
// judged by the fingerprint it gives (kiss_seed_words_fp, one full key
// derivation), and the search stops at the first that gives the one on the
// paper.
//
// Order, cheapest first: one swap, one look alike twin, the small mistakes
// (mistake by mistake: each one alone when it is a spelled alike word, then
// with every later mistake on other seed words), then every other word,
// position by position. A spelled alike word tried alone is tried again in
// that last pass: about 6 derivations, kept for a simpler order. On 12 seed words about 380
// tries reach the key derivation in the small mistakes and 1,540 in the last
// pass; on 24 about 100 and 190 (the checksum is 4 bits against 8).
//
// Stepped, so a screen can show progress and a worker can run it. The state
// holds the seed words: kiss_fpsearch_wipe when done with it, whatever the end.
#define KISS_FIX_CHANGE 0   // word `pos` is list word `word`
#define KISS_FIX_SWAP   1   // words `pos` and `pos + 1` trade places
typedef struct { uint8_t kind, pos; uint16_t word; } kiss_fix_t;
// Spelled alike words for one seed word: "wine" style words have up to 36.
#define KISS_CLOSE_MAX 40
#define KISS_SMALL_MAX (23 + 24 * KISS_CLOSE_MAX)
typedef struct {
    uint16_t idx[24];
    uint8_t n;
    uint8_t fp[4];
    uint32_t next, total;   // tries looked at, and how many there are
    uint32_t derived;       // tries that reached the key derivation
    bool done, found;
    bool failed;            // a key derivation failed: ended, nothing judged
    uint8_t nfix;           // fixes in the answer, 1 or 2, when found
    kiss_fix_t fix, fix2;   // valid when found; fix2 only when nfix is 2
    // The small mistakes: the n - 1 swaps, then each seed word's spelled
    // alike words (twins included), seed word by seed word.
    uint16_t nsmall;
    uint8_t small_pos[KISS_SMALL_MAX];
    uint16_t small_word[KISS_SMALL_MAX];
    uint32_t small_at, small_n;  // the small mistakes pass in the order
    uint16_t ca, cb;        // its place: mistake ca, with cb (ca alone when equal)
} kiss_fpsearch_t;
// 0, or -1 when `mnemonic` is not 12 or 24 list words. The words need not
// pass the checksum.
int kiss_fpsearch_init(kiss_fpsearch_t *s, const char *mnemonic, const uint8_t fp[4]);
// Up to `budget` key derivations, and the checksum tries between them (at
// most 4096 a call, so a call stays short). 1 when finished, 0 when not.
int kiss_fpsearch_step(kiss_fpsearch_t *s, int budget);
// The seed words with the found fix in them, spaced, into out. 0 on success.
int kiss_fpsearch_words(const kiss_fpsearch_t *s, char *out, size_t n);
// The typed seed words themselves, before a search: 1 they already give `fp`,
// 0 they do not (a failed checksum included), -1 they could not be judged.
int kiss_fpsearch_typed(const char *mnemonic, const uint8_t fp[4]);
void kiss_fpsearch_wipe(kiss_fpsearch_t *s);

// The master fingerprint of `mnemonic` with NO passphrase: the code that goes
// on the paper under these seed words. 0 on success, nonzero for words that
// are not valid BIP39. One full PBKDF2.
int kiss_seed_words_fp(const char *mnemonic, uint8_t out[4]);

// ---- backup verification ----
// Compare two space-separated mnemonics word by word. Returns the 0-based index
// of the FIRST differing word (so the UI can say "word #N"), or -1 if identical.
// A different word count counts as a mismatch at the first missing/extra word.
// Reveals only the position, never the correct word.
int kiss_seed_diff_word(const char *typed, const char *stored);

#ifndef ESP_PLATFORM
// Host-only persistence fault seam used by transition tests.
#define WSEED_TEST_FAIL_MODE_WRITE  (1u << 0)
#define WSEED_TEST_FAIL_SEED_REMOVE (1u << 1)
// The residue scrub, failing the one way that matters: the store is erased and
// the mnemonic cannot be put back. There is no way to provoke it through the
// other seams -- storage_write_keep consumes the one-shot MODE_WRITE before the
// scrub ever runs.
#define WSEED_TEST_FAIL_SCRUB       (1u << 2)
// storage_write_keep's readback, failing after the write committed: the
// KEEP way into WSEED_ERR_RECOVER.
#define WSEED_TEST_FAIL_VERIFY      (1u << 3)
// The mode read that confirms an SD publish, failing after the mode write and
// the drop of the internal copy both went through.
#define WSEED_TEST_FAIL_PUBLISH_READ (1u << 4)
// storage_write_keep: both writes went through, then a step after them
// reported an error, the way an NVS commit can on device.
#define WSEED_TEST_FAIL_KEEP_LATE   (1u << 5)
// storage_erase failing before it erases anything.
#define WSEED_TEST_FAIL_ERASE_EARLY (1u << 6)
// The stored mode cannot be read.
#define WSEED_TEST_FAIL_MODE_READ   (1u << 7)
// storage_write_keep: the store rejects the blob outright and reports an
// error it might also give after writing, so the readback decides.
#define WSEED_TEST_FAIL_KEEP_REJECT (1u << 8)
void kiss_seed_test_fail_next(unsigned flags);
// The same faults, each firing on its first two chances.
void kiss_seed_test_fail_twice(unsigned flags);
// Let the next n armed checks pass before the faults fire.
void kiss_seed_test_fail_skip(int n);
// What a power cut takes: everything this layer holds in RAM (the staging,
// the RAM wallet, the flags), as if the device had just booted.
void kiss_seed_test_reboot(void);
#endif

// ---- entropy quality note ----
// What the device thought of the draw its seed was made from: 0 = nothing to
// say, otherwise a verdict. Every seed creating path writes it, so a clean
// rebuild clears a previous one.
//
// This exists because a warning shown once, at the most excited moment of
// setup, is a warning the product forgot on the owner's behalf. The seed is a
// hash by the time anything downstream sees it, so nothing later can notice the
// input was fifty presses of one key; the judgement happens on the raw material
// (kiss_dice_q.c, kiss_cards_q.c) and this is where the answer is kept.
//
// NOT host only, despite sitting next to the test seam above. Both callers --
// kiss_setup.c (writes) and kiss_info.c (reads) -- are unguarded, and the
// definitions in kiss_seed.c are unguarded too, so a declaration hidden from
// the device build is an implicit declaration on the device build and nothing
// else. It was inside the #ifndef until this comment was written.
//
// Device wide, never per wallet, and deliberately not keyed by fingerprint:
// the draw made one master seed and every passphrase wallet descends from it,
// so this reveals nothing about how many wallets exist.
// Packed so the reader can tell WHICH path spoke, because the two wear
// different titles. 0 is "nothing to say" and every path writes it on a clean
// seed, which is what clears a previous device's verdict.
//
// 1..15 are dice verdicts written by firmware from before dice became a hard
// stop. Nothing writes them any more; they are still READ so a device that
// upgrades keeps telling the truth about the seed it already has.
#define WSEED_ENTQ_NONE   0
#define WSEED_ENTQ_DICE   0x00   // legacy: a bare WD_Q_* in 1..15
#define WSEED_ENTQ_CARDS  0x20   // this bit set, WC_Q_* in the low nibble
#define WSEED_ENTQ_IS_CARDS(v) (((v) & 0xF0) == WSEED_ENTQ_CARDS)

void kiss_seed_set_entropy_note(int v);
int  kiss_seed_entropy_note(void);

// ---- how this seed was made ----
// Which path produced the seed the device is holding. The note above says what
// the device THOUGHT of the draw; this says where the draw came from, and it is
// the one fact an owner cannot recover by looking at the words.
//
// Device wide and written by every staging path, like the note. 0 means nothing
// was recorded -- a seed made before this existed, which is a real answer and
// not an error.
#define WSEED_SRC_NONE     0
#define WSEED_SRC_MIX      1   // camera + chip + taps + timing
#define WSEED_SRC_DICE     2   // d6 rolls, hashed
#define WSEED_SRC_CARDS    3   // the owner's own blind draw
#define WSEED_SRC_RESTORE  4   // words typed in from elsewhere
#define WSEED_SRC_QR       5   // a seed QR, read off the camera: no longer
                               // possible, kept for seeds loaded that way before
#define WSEED_SRC_KEF      6   // an encrypted backup
#define WSEED_SRC_COIN     7   // coin flips, hashed: the dice path in base 2.
                               // Its own number rather than folded into DICE,
                               // because which one the owner actually did is
                               // exactly the kind of fact this record exists
                               // for and the words can never say it.

void kiss_seed_set_source(int v);
int  kiss_seed_source(void);
