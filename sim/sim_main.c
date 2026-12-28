// Headless LVGL simulator for the FRUIT ISLAND game.
// Compiles the REAL game code (main/main.c with -DSIMULATOR) against desktop
// LVGL, renders into an in-memory RGB565 framebuffer, scripts touch input, and
// dumps frames to .ppm so the actual rendering can be inspected without hardware.
#include "lvgl.h"
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include "i18n.h"
#include "kiss_crypto.h"
#include "kiss_rngaudit.h"  // kiss_rngaudit_sim_result: the once-in-500 renders
#include "kiss_simpath.h"  // KISS_SIM_TMP: one run's scratch is its own
// Who is holding the lock, in the refusal the loser prints. Both binaries
// are this file: the gate build is the same walk with the checks compiled in.
#ifdef OVERLAPCHECK
#define WALK_NAME "kissoverlap"
#else
#define WALK_NAME "fruitsim"
#endif
#include "platform_sd.h"    // the proof stub writes a real (small) file
#include "kiss_seed_sd.h"   // SDSEED_FILENAME: the move stub keeps it truthful
#include "sha256/sha256.h"  // cUR's, real hash for the stub's junk
#include "kiss_duress_ui.h"   // the no-passphrase stop, unreachable by tapping
#include "kiss_ykwatch.h"
#include "kiss_yubikey_ui.h"   // the YUBIKEY screens, leaves on the seam
#include "kiss_fw.h"          // the SD firmware seams: no flash here, no key
#include "kiss_fw_ui.h"       // its screens, opened directly like the above
#include "kiss_sign.h"        // kiss_sign_test_armed: HOLD TO SIGN is a colour
#include "kiss_duress.h"
#include "kiss_gword.h"      // the owner's word, stored and cleared by the walks
#include "kiss_setup.h"      // kiss_setup_restoring: which passphrase flow follows
#include "kiss_cardtask.h"   // the card worker's states, set by hand: no reader here
void kiss_begin_setup(void);  // main.c: the REPLACE WALLET door into the wizard
#include "kiss_info.h"
#include "kiss_recv.h"    // sim-only hook for the derivation path "?"
#include "kiss_settings.h"
#include "kiss_terms.h"
#include "kiss_word_ui.h"
#include "kiss_theme.h"   // SIM_ACCENT picks the theme the walk renders in
#include "kiss_ui.h"
#include "kiss_backup.h"
#include "kiss_usage.h"      // the reuse guard, so the walk can light the USED lamp

// The canvas is the board's: 800x480 on the Guition (the device reaches it via
// a one-time panel rotation at boot), 480x320 on the 3.5in. The walk's scripted
// points are written in the wide canvas and scaled in touch().
#include "kiss_board.h"
#include "kiss_touch.h"   // the same touch cache the board reads through
#define HRES SCREEN_W
#define VRES SCREEN_H

void build_game(void);  // from main/main.c
// The walks start on a device already on this build: its one time update
// notice was seen long ago. Marking the update done first makes the boot's
// own kiss_duress_migrate a no-op, as it is on every boot after the first.
// The notice itself is opened directly, as a leaf, near the end of the walk.
static void sim_boot_game(void)
{
  (void)kiss_duress_migrate(false);
  build_game();
}

static uint16_t g_fb[HRES * VRES];
static int g_tx, g_ty;
static bool g_pressed;

// Render-cost instrumentation. The sim can't measure wall-clock lag (desktop is
// orders of magnitude faster than the P4), but it sees every pixel LVGL flushes,
// and per-frame redraw area is exactly what the P4 software renderer is slow at.
// So this counts flushed pixels -> an objective proxy for device render cost.
static long g_flush_px;
static long g_flush_n;      // number of flush calls
static long g_flush_max;    // largest single flush area

// platform seam: the game reads "touch" from here
//
// THROUGH THE SAME CACHE THE BOARD READS THROUGH (main/kiss_touch.h), which is
// the only way a gate on this side can see the thing that was wrong. g_pressed
// stays the raw LEVEL a script sets and clears -- the controller is the one part
// of the seam nothing here can model -- and the two readers below are served
// exactly as they are on glass: the collector gets the edges it has not been
// shown, replayed at each contact's own point and dropped once they are too old
// to be an input, and the indev gets the level. Both taps of a double tap
// landing inside one LVGL pass is then a thing the walk can actually script:
// two touch/release pairs with no pump between them, which is what a repaint
// long enough to hide the lift looks like from the collector's side.
//
// NOT reflected when the device is upside down, and that is the honest
// composition rather than a gap. On glass the reflection in the board's touch
// map exists to UNDO the one in the picture: the owner sees a control at the
// physical spot its canvas position reflects to, and the touch map turns that
// spot back into the canvas position. Here there is no physical frame -- the
// walk's taps are canvas points, taken from the object tree -- so the two
// reflections would cancel and the only thing they could do is disagree.
// Whether the device's pair actually cancels is a hardware verdict, and it is
// the one that matters most: display flipped without touch is an owner whose
// drawn unlock word stops matching (kiss_gword.c).
bool platform_read_touch(int *x, int *y) {
  return kiss_touch_edge(x, y, lv_tick_get());
}

bool platform_read_touch_ui(int *x, int *y) { return kiss_touch_level(x, y); }

// The scripted level, posted the way a sampler that never misses a frame would
// post it: one edge per state change, at the point the script named. There is no
// debounce on this side because there is nothing to debounce -- a flag does not
// lose contact with the glass.
static void post_touch(void) {
  kiss_touch_post(g_pressed, g_tx, g_ty, lv_tick_get());
}

// crypto seam: the sim has no libwally; fake a passphrase-dependent fingerprint
// (empty passphrase yields the real dev-seed value so screens match the device)
static int s_sim_held_words_shown(void);
static void s_sim_held_words_code(unsigned char out[4]);
int kiss_fingerprint(const char *passphrase, unsigned char out[4]) {
  // The seed words alone, once they are a repair's: the code its row showed.
  if (!passphrase && s_sim_held_words_shown()) { s_sim_held_words_code(out); return 0; }
  unsigned char h = 0;
  for (const char *p = passphrase ? passphrase : ""; *p; p++) h = (h * 31) ^ *p;
  out[0] = 0x73 ^ h; out[1] = 0xC5 ^ h; out[2] = 0xDA ^ h; out[3] = 0x0A ^ h;
  return 0;
}

// Entropy source seam. On the device kiss_trng_start switches the SAR ADC
// noise source on and the flag records that it happened; on the host the
// callers reach /dev/urandom, which needs no switch, so the flag is the whole
// implementation. It is still a flag rather than a constant true, because the
// Settings footer reports it and the walk should render the state a booted
// device is in, not the state of a process that skipped boot.
static bool s_sim_trng;
void kiss_trng_start(void) { s_sim_trng = true; }
bool kiss_trng_live(void) { return s_sim_trng; }

// The randomness audit's byte stream, deterministic on purpose: one seed, one
// histogram, one chi square score in every walk photograph. test_rngq.c pins
// this seed's score as a golden value (105.920, PASS), so the picture the
// walk saves is a picture a test has already judged. Byte p of the run is
// splitmix step p+1 from the seed, whatever the call sizes were: test_fill
// advances its seed by the splitmix increment once per byte, so continuing at
// position p means starting the seed p increments along. The walk rewinds
// before each entry so a re-entered screen fills identically.
#include "kiss_rngq.h"
#define RNGQ_SIM_SEED 0x4B495353u             // "KISS"; must match test_rngq.c
#define SPLITMIX_GAMMA 0x9E3779B97F4A7C15ull  // must match kiss_rngq_test_fill
static uint64_t s_sim_rng_pos;
void kiss_trng_fill(unsigned char *out, size_t n) {
  kiss_rngq_test_fill(RNGQ_SIM_SEED + s_sim_rng_pos * SPLITMIX_GAMMA, out, n);
  s_sim_rng_pos += n;
}
static void sim_rng_rewind(void) { s_sim_rng_pos = 0; }

// step-7 seams: the seed store is a RAM flag. A fresh sim run starts SEEDED so
// the legacy script flows unchanged; the wizard test at the end wipes first.
#include <string.h>
#include "kiss_seed.h"
#include "kiss_wipe.h"
static char s_sim_seed[256] =
    "abandon abandon abandon abandon abandon abandon "
    "abandon abandon abandon abandon abandon about";
static int s_sim_has_seed = 1;
static char s_sim_pending[256];
static int s_sim_has_pending;
static int s_sim_mode;
static int s_sim_pending_mode = -1;   // staged wizard answer, -1 = none
static int s_sim_sd_present = 1;      // hot-plug state for the unlock gate
// A seed card's words, held for one session (kiss_seed_open_temp).
static int s_sim_temp;
static char s_sim_temp_words[256];
int kiss_seed_exists(void) { return s_sim_has_seed || s_sim_has_pending || s_sim_temp; }
int kiss_seed_open_temp(const char *m) {
  if (!m || !*m || s_sim_has_pending) return -1;
  snprintf(s_sim_temp_words, sizeof s_sim_temp_words, "%s", m);
  s_sim_temp = 1;
  return 0;
}
bool kiss_seed_temp_open(void) { return s_sim_temp != 0; }
void kiss_seed_drop_temp(void) {
  s_sim_temp = 0;
  memset(s_sim_temp_words, 0, sizeof s_sim_temp_words);
}
int kiss_seed_store(const char *m) {
  snprintf(s_sim_seed, sizeof s_sim_seed, "%s", m);
  s_sim_has_seed = 1;
  return 0;
}
// One-shot read failure: an SD wallet whose card has gone, at the moment a
// screen asks for the seed words.
static int s_sim_load_fail;
// What a backup check's caller saw, read inside its own return callback.
static int s_sim_nsv_called, s_sim_nsv_ok, s_sim_nsv_full;
static void sim_no_seed_verify_done(void)
{
  s_sim_nsv_called = 1;
  s_sim_nsv_ok = kiss_setup_verify_succeeded();
  s_sim_nsv_full = kiss_setup_verify_full();
}
int kiss_seed_load(char *out, size_t n) {
  if (s_sim_load_fail) { s_sim_load_fail = 0; return WSEED_ERR_SD_MISSING; }
  if (s_sim_temp) { snprintf(out, n, "%s", s_sim_temp_words); return 0; }
  if (s_sim_has_pending) { snprintf(out, n, "%s", s_sim_pending); return 0; }
  if (s_sim_mode == WSEED_MODE_SD && !s_sim_sd_present)
    return WSEED_ERR_SD_MISSING;
  if (!s_sim_has_seed) return -1;
  snprintf(out, n, "%s", s_sim_seed);
  return 0;
}
// The words kiss_seed_load would hand out, without spending its one-shot
// failure seam.
static int s_sim_seed_words_are(const char *m) {
  const char *w = s_sim_temp ? s_sim_temp_words
                : s_sim_has_pending ? s_sim_pending
                : s_sim_has_seed ? s_sim_seed : NULL;
  return w && strcmp(w, m) == 0;
}
// One-shot failure seam: NVS erase/commit CAN fail on the device, and the
// COULD NOT ERASE screen is only reachable through that failure -- with no
// seam it is a titled screen the walk never opens, which is exactly the
// blindness the coverage gate exists to name.
static int s_sim_wipe_fail;
int kiss_seed_wipe(void) {
  if (s_sim_wipe_fail) { s_sim_wipe_fail = 0; return -1; }
  s_sim_has_seed = 0;
  s_sim_has_pending = 0;
  s_sim_temp = 0;
  memset(s_sim_temp_words, 0, sizeof s_sim_temp_words);
  return 0;
}
// The walk's check screen stop needs words that fail the checksum: the
// repairs are offered only then. Set around that stop and nowhere else.
static int g_sim_validate_fail;
int kiss_seed_validate(const char *m) { (void)m; return g_sim_validate_fail ? -1 : 0; }
// The device compares against the real BIP39 test vector; the walk never types
// it, so the stub can answer no and the degenerate paths stay under test.
bool kiss_seed_is_test_vector(const char *m) { (void)m; return false; }

// Pen slips: the real search needs wally's validator and is held to the
// BIP39 vectors by kisstest. The walk needs the screen's SHAPE: two repairs,
// word #2 and word #6, and a code per repair that differs.
// g_sim_nslips 4 puts a repair behind MORE, the way "wage" has four.
static int g_sim_nslips = 2;
int kiss_seed_slips_from(const char *m, int skip, kiss_slip_t out[], int max) {
  if (!m || skip < 0) return -1;
  const kiss_slip_t four[4] = { { 1, 6 }, { 5, 9 }, { 8, 12 }, { 10, 15 } };
  for (int i = skip; i < g_sim_nslips && i - skip < max; i++) out[i - skip] = four[i];
  return g_sim_nslips;
}
int kiss_seed_slips(const char *m, kiss_slip_t out[], int max) {
  return kiss_seed_slips_from(m, 0, out, max);
}
// One code per set of words. The words the walk holds give 73C5DA0A, as
// kiss_fingerprint(NULL) says in the sim; a repair's words get a code of their
// own, and keep it once they are picked and held: every set a repair row has
// shown is remembered, so the code on the row is the code the fingerprint
// screen shows after the pick.
static int s_sim_seed_words_are(const char *m);
static uint32_t s_sim_shown[16];
static int s_sim_nshown;
static uint32_t sim_words_hash(const char *m) {
  uint32_t h = 2166136261u;
  for (const char *p = m ? m : ""; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
  return h;
}
static int sim_words_shown(const char *m) {
  const uint32_t h = sim_words_hash(m);
  for (int i = 0; i < s_sim_nshown; i++) if (s_sim_shown[i] == h) return 1;
  return 0;
}
static void sim_words_code(const char *m, uint8_t out[4]) {
  unsigned char h = 0;
  for (const char *p = m ? m : ""; *p; p++) h = (unsigned char)((h * 31) ^ *p);
  out[0] = 0x1A ^ h; out[1] = 0x2B ^ h; out[2] = 0x3C ^ h; out[3] = 0x4D ^ h;
}
// The walk's own seed words (what the stand in seed maker hands out) are
// 73C5DA0A whatever is held at the time a screen asks.
static int sim_words_canonical(const char *m) {
  static const char *const SW[] = {
    "gravity", "machine", "north", "sort", "system", "female", "filter",
    "attitude", "volume", "fold", "club", "stay", "feature", "office",
    "ecology", "stable", "narrow", "fence", "abandon", "ability", "able",
    "about", "zone", "zoo"};
  for (int n = 12; n <= 24; n += 12) {
    char w[256] = "";
    for (int i = 0; i < n; i++)
      snprintf(w + strlen(w), sizeof w - strlen(w), "%s%s", i ? " " : "", SW[i]);
    if (!strcmp(w, m)) return 1;
  }
  return 0;
}
int kiss_seed_words_fp(const char *m, uint8_t out[4]) {
  if (m && (s_sim_seed_words_are(m) || sim_words_canonical(m)) && !sim_words_shown(m)) {
    out[0] = 0x73; out[1] = 0xC5; out[2] = 0xDA; out[3] = 0x0A;
    return 0;
  }
  if (m && !sim_words_shown(m))
    s_sim_shown[s_sim_nshown++ % 16] = sim_words_hash(m);
  sim_words_code(m, out);
  return 0;
}
int kiss_seed_degenerate(const char *m) { (void)m; return 0; }
int kiss_seed_degenerate_checked(const char *m) { return m && *m ? 0 : -1; }
// One-shot: the next staging refuses valid words with this code, as a flash
// that cannot read its mode (WSEED_ERR_STAGE_MODE) or a signer holding other
// words (WSEED_ERR_STAGE_BUSY) does. Opens the SEED WORDS NOT TAKEN screen.
static int g_sim_stage_fail;
static uint32_t s_sim_stage_gen;
static int s_sim_staged_typed;
int kiss_seed_stage(const char *m) {
  if (g_sim_stage_fail) { const int rc = g_sim_stage_fail; g_sim_stage_fail = 0; return rc; }
  snprintf(s_sim_pending, sizeof s_sim_pending, "%s", m);
  s_sim_has_pending = 1;
  s_sim_staged_typed = 0;
  s_sim_stage_gen++;
  return 0;
}
uint32_t kiss_seed_stage_gen(void) { return s_sim_stage_gen; }
void kiss_seed_mark_typed(void) { s_sim_staged_typed = s_sim_has_pending; }
bool kiss_seed_staged_typed(void) { return s_sim_staged_typed && s_sim_has_pending; }
static int s_sim_held_words_shown(void) {
  const char *w = s_sim_temp ? s_sim_temp_words
                : s_sim_has_pending ? s_sim_pending
                : s_sim_has_seed ? s_sim_seed : NULL;
  return w && sim_words_shown(w);
}
static void s_sim_held_words_code(unsigned char out[4]) {
  sim_words_code(s_sim_has_pending ? s_sim_pending : s_sim_seed, out);
}
// One-shot: the next commit reports the staged copy may be the only one left.
// Real NVS cannot be told to lose a wallet, and without this the walk cannot
// reach the recovery screen at all -- which is how the generic setup STOP came
// to be shown there, telling an owner to start again over the last copy of
// their words. Set from the walk, cleared as it fires.
int g_sim_commit_recover;

int kiss_seed_commit(void) {
  if (g_sim_commit_recover) { g_sim_commit_recover = 0; return WSEED_ERR_RECOVER; }
  if (!s_sim_has_pending) return -1;
  if (s_sim_pending_mode >= 0) s_sim_mode = s_sim_pending_mode;
  s_sim_pending_mode = -1;
  if (s_sim_mode == WSEED_MODE_AMNESIC) {
    s_sim_has_seed = 0;          // the old stored wallet goes WITH the commit
    return 0;                    // the new words stay in RAM until the lock
  }
  if (s_sim_mode == WSEED_MODE_SD && !s_sim_sd_present)
    return WSEED_ERR_SD_MISSING;
  snprintf(s_sim_seed, sizeof s_sim_seed, "%s", s_sim_pending);
  s_sim_has_seed = 1;
  s_sim_has_pending = 0;
  s_sim_staged_typed = 0;
  s_sim_stage_gen++;
  return 0;
}
void kiss_seed_discard(void) {
  s_sim_has_pending = 0; s_sim_pending_mode = -1;
  s_sim_staged_typed = 0; s_sim_stage_gen++;
}
// This stub never fails a forget, so nothing is ever owed; the walk opens the
// screen for an owed one directly.
int kiss_seed_forget_owed(void) { return 0; }
void kiss_seed_settle_owed(void) {}
bool kiss_seed_must_keep(void) { return false; }
bool kiss_seed_unconfirmed(void) { return false; }
int kiss_seed_keep_active(void) { return -1; }
static const char *SIM_WORDS[] = {
  "gravity", "machine", "north", "sort", "system", "female", "filter",
  "attitude", "volume", "fold", "club", "stay", "feature", "office",
  "ecology", "stable", "narrow", "fence", "abandon", "ability", "able",
  "about", "zone", "zoo"};
// SEARCH BY FINGERPRINT's search, in shape: the real one is held to BIP39 by kisstest.
// The order's length is the real one's in form (the small mistakes pass has a
// stand in length), walked a block a step so the walk sees the progress move.
// Code 5EED0C0D is found at word #5, "fold" in place of "system", 60% of the
// way through the last pass; 5EED0C0E halfway through the small mistakes, as
// two fixes: word #3 changed and words #7 and #8 swapped. Any other code runs
// out.
int kiss_fpsearch_init(kiss_fpsearch_t *s, const char *m, const uint8_t fp[4]) {
  if (!s || !m || !fp) return -1;
  memset(s, 0, sizeof *s);
  int n = 0;
  for (const char *p = m; *p;) {
    while (*p == ' ') p++;
    if (!*p) break;
    size_t l = 0;
    while (p[l] && p[l] != ' ') l++;
    int k = -1;
    for (int i = 0; i < 24 && k < 0; i++)
      if (strlen(SIM_WORDS[i]) == l && !strncmp(SIM_WORDS[i], p, l)) k = i;
    if (k < 0 || n == 24) { memset(s, 0, sizeof *s); return -1; }
    s->idx[n++] = (uint16_t)k;
    p += l;
  }
  if (n != 12 && n != 24) { memset(s, 0, sizeof *s); return -1; }
  s->n = (uint8_t)n;
  memcpy(s->fp, fp, 4);
  s->small_at = (uint32_t)(n - 1) + (uint32_t)n * 2048u;
  s->small_n = 6000;
  s->total = s->small_at + s->small_n + (uint32_t)n * 2048u;
  return 0;
}
// Tries a step: the walk slows it to hold a search past the login deadline.
static uint32_t g_sim_find_stride = 1024;
// The walk's failed key derivation: the search ends with nothing judged.
static bool g_sim_find_fail;
int kiss_fpsearch_step(kiss_fpsearch_t *s, int budget) {
  static const uint8_t hit[4] = { 0x5E, 0xED, 0x0C, 0x0D };
  static const uint8_t hit2[4] = { 0x5E, 0xED, 0x0C, 0x0E };
  if (!s || !s->n) return 1;
  if (g_sim_find_fail) { s->failed = s->done = true; return 1; }
  const uint32_t last = s->small_at + s->small_n;
  const uint32_t at = last + (uint32_t)s->n * 2048u * 6u / 10u;
  const uint32_t at2 = s->small_at + s->small_n / 2u;
  for (int i = 0; i < budget && !s->done; i++) {
    s->next += g_sim_find_stride;
    s->derived++;
    if (!memcmp(s->fp, hit, 4) && s->next >= at) {
      s->found = s->done = true;
      s->nfix = 1;
      s->fix.kind = KISS_FIX_CHANGE; s->fix.pos = 4; s->fix.word = 9;
    } else if (!memcmp(s->fp, hit2, 4) && s->next >= at2) {
      s->found = s->done = true;
      s->nfix = 2;
      s->fix.kind = KISS_FIX_CHANGE; s->fix.pos = 2; s->fix.word = 10;
      s->fix2.kind = KISS_FIX_SWAP; s->fix2.pos = 6;
    } else if (s->next >= s->total) {
      s->next = s->total;
      s->done = true;
    }
  }
  return s->done ? 1 : 0;
}
// The typed seed words before a search, by the words_fp stand in above. The
// walk's failed judgement of them: SEARCH STOPPED, no search started.
static bool g_sim_find_typed_fail;
bool kiss_fpfind_test_running(void);
int kiss_fpsearch_typed(const char *m, const uint8_t fp[4]) {
  uint8_t have[4];
  if (g_sim_find_typed_fail || !m || !fp) return -1;
  if (kiss_seed_words_fp(m, have) != 0) return 0;
  return !memcmp(have, fp, 4);
}
int kiss_fpsearch_words(const kiss_fpsearch_t *s, char *out, size_t n) {
  if (!s || !out || !s->found) return -1;
  uint16_t c[24];
  memcpy(c, s->idx, sizeof c);
  for (int f = 0; f < (s->nfix == 2 ? 2 : 1); f++) {
    const kiss_fix_t *x = f ? &s->fix2 : &s->fix;
    if (x->kind == KISS_FIX_SWAP) { c[x->pos] = s->idx[x->pos + 1]; c[x->pos + 1] = s->idx[x->pos]; }
    else c[x->pos] = x->word;
  }
  size_t o = 0;
  for (int i = 0; i < s->n && o < n; i++)
    o += (size_t)snprintf(out + o, n - o, "%s%s", i ? " " : "", SIM_WORDS[c[i] % 24]);
  kiss_wipe(c, sizeof c);
  return o < n ? 0 : -1;
}
void kiss_fpsearch_wipe(kiss_fpsearch_t *s) { if (s) memset(s, 0, sizeof *s); }

int kiss_seed_from_entropy(const uint8_t *e, size_t len, char *out, size_t n) {
  (void)e;
  int count = len == 32 ? 24 : 12;
  size_t o = 0;
  for (int i = 0; i < count && o + 12 < n; i++)
    o += (size_t)snprintf(out + o, n - o, "%s%s", i ? " " : "", SIM_WORDS[i]);
  return 0;
}
// Source 3 (taps) + the three-way mix. The real fold lives in kiss_tapent.c
// and kiss_crypto.c and needs wally's SHA256; the sim links no crypto, same
// reason as the seed stub above. Here they only have to let the tap screen
// advance and complete. kisstest exercises the real versions. 64 == WTAP_TARGET.
static unsigned s_sim_taps;
void kiss_tapent_reset(void) { s_sim_taps = 0; }
int kiss_tapent_tap(uint64_t us, uint32_t cyc, int16_t x, int16_t y) {
  (void)us; (void)cyc; (void)x; (void)y;
  if (s_sim_taps >= 64) return 0;
  s_sim_taps++;
  return 1;
}
unsigned kiss_tapent_count(void) { return s_sim_taps; }
int kiss_tapent_take(uint8_t out[32]) {
  if (s_sim_taps < 64) return -1;
  for (int i = 0; i < 32; i++) out[i] = (uint8_t)(i * 7);
  return 0;
}
// The strip the tap screen draws reads this. It has to CHANGE with the count,
// or the walk photographs a stationary row and the stop that exists to tell a
// live strip from a dead one proves nothing. Not a hash and not entropy: a
// value that stirs on every tap, which is all the screen asks of it.
void kiss_tapent_peek(uint8_t out[32]) {
  for (int i = 0; i < 32; i++)
    out[i] = (uint8_t)(i * 31 + s_sim_taps * 71 + (s_sim_taps << 3));
}
// Dice source (verifiable path). Real logic + SHA256 live in kiss_dice.c and
// are exercised by kisstest; the sim links no crypto, so this stub only has to
// let the dice screen advance and complete. The QUALITY judge is not stubbed:
// kiss_dice_q.c needs no crypto and links for real, so the walk renders true
// verdicts against this buffer — a fake WD_Q_OK would leave the warning screen
// unrendered by every gate, which is exactly the drift this walk exists to
// catch. Constants come from the header so a raised DICE_MAX cannot silently
// cap the sim under the screen it is walking.
#include "kiss_dice.h"
static char     s_sim_dice[DICE_MAX + 1];
static unsigned s_sim_dn;
static unsigned s_sim_dbase = 6;
void kiss_dice_reset(unsigned base) {
  s_sim_dn = 0; s_sim_dice[0] = 0; s_sim_dbase = (base == 2) ? 2 : 6;
}
unsigned kiss_dice_base(void) { return s_sim_dbase; }
int kiss_dice_roll(int face) {
  if (face < 1 || (unsigned)face > s_sim_dbase) return 0;
  if (s_sim_dn >= DICE_MAX) return 0;
  // The digit map is the device's, not an approximation of it: base 2 records
  // '0'/'1' so the strings the walk builds are the strings the judge grades.
  s_sim_dice[s_sim_dn++] = (char)((s_sim_dbase == 2 ? '0' : '1') + face - 1);
  s_sim_dice[s_sim_dn] = 0;
  return 1;
}
int kiss_dice_undo(void) {
  if (s_sim_dn == 0) return 0;
  s_sim_dice[--s_sim_dn] = 0;
  return 1;
}
unsigned kiss_dice_count(void) { return s_sim_dn; }
const char *kiss_dice_digits(void) { return s_sim_dice; }
int kiss_dice_take(uint8_t *out, unsigned len) {
  if (!out || (len != 16 && len != 32)) return -1;
  if (s_sim_dn < kiss_dice_floor(s_sim_dbase, len)) return -1;
  for (unsigned i = 0; i < len; i++) out[i] = (uint8_t)(i * 3 + 1);
  return 0;
}
int kiss_dice_peek(uint8_t out[32]) {
  if (!out) return -1;
  // no real SHA in the sim: a value that visibly moves as rolls are added, so
  // the fingerprint label can be walked and shot for the docs.
  for (int i = 0; i < 32; i++) out[i] = (uint8_t)(i + s_sim_dn);
  return 0;
}
// Last word source (cards path). The real enumeration needs wally's BIP39
// validator and is exercised by kisstest; the walk only needs the right SHAPE:
// 8 candidates after a 23 word prefix, 128 after 11, real-looking labels.
#include "kiss_lastword.h"
int kiss_lastword_candidates(const char *partial, uint16_t out[WLAST_MAX]) {
  if (!partial) return -1;
  int words = 1;
  for (const char *p = partial; *p; p++)
    if (*p == ' ') words++;
  if (words != 11 && words != 23) return -1;
  int n = words == 23 ? 8 : 128;
  for (int i = 0; i < n; i++) out[i] = (uint16_t)i;
  return n;
}
const char *kiss_lastword_word(uint16_t i) {
  return i < 2048 ? SIM_WORDS[i % 24] : NULL;
}
// The walk's 24 fake words stand in for the 2048 word list, so their INDICES
// have to spread the way real ones do: 83 apart is far wider than WC_NEAR, so
// an ordinary typed set judges clean and the flagged shapes stay exactly where
// the walk puts them on purpose. index() and word() are deliberately NOT
// inverses here -- nothing in the flow round trips them, the judge and the
// checksum card only read index(), the picker only reads word() -- and
// kisstest owns the real pair. i*83 runs to four digits too, so the widest
// number chip the card can draw is the one the walk already draws.
int kiss_lastword_index(const char *w) {
  for (int i = 0; i < 24; i++)
    if (strcmp(SIM_WORDS[i], w) == 0) return i * 83;
  return -1;
}
int kiss_entropy_mix3(const uint8_t a[32], const uint8_t b[32],
                        const uint8_t c[32], uint8_t out[32]) {
  if (!a || !b || !c || !out) return -1;
  for (int i = 0; i < 32; i++) out[i] = (uint8_t)(a[i] ^ b[i] ^ c[i]);
  return 0;
}
int kiss_entropy_mix4(const uint8_t a[32], const uint8_t b[32],
                        const uint8_t c[32], const uint8_t d[32],
                        uint8_t out[32]) {
  if (!a || !b || !c || !d || !out) return -1;
  for (int i = 0; i < 32; i++) out[i] = (uint8_t)(a[i] ^ b[i] ^ c[i] ^ d[i]);
  return 0;
}
// A leg of the seed fold, so the walk has to link it.
// The real one measures two clocks against each other and kisstest exercises
// that; a scripted walk has no clocks worth measuring, so this only has to be
// non-constant and succeed. Nothing here is entropy and nothing here claims to
// be -- the walk never keeps a seed.
int kiss_jitter(uint8_t out[32]) {
  if (!out) return -1;
  static uint32_t s = 0x2545F491u;
  for (int i = 0; i < 32; i++) {
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    out[i] = (uint8_t)(s & 0xFF);
  }
  return 0;
}
// The receipt tag the tap path prints per leg. kisstest pins the real hash;
// the walk only needs a tag that follows its leg, so four legs print four
// different tags on the stop that photographs them.
int kiss_entropy_tag(const uint8_t leg[32], uint8_t tag[2]) {
  if (!leg || !tag) return -1;
  tag[0] = tag[1] = 0;
  for (int i = 0; i < 32; i++) tag[i & 1] = (uint8_t)(tag[i & 1] * 31 + leg[i]);
  return 0;
}

// storage mode: the real logic + its edge cases live in kiss_seed.c and are
// covered by kisstest. Here it only has to steer the screens -- but it has to
// steer them the same way, so the staged-vs-applied split is mirrored: the
// wizard stages, commit applies, and only an explicit set_mode erases now.
int kiss_seed_mode(void) {
  if (s_sim_temp) return WSEED_MODE_AMNESIC;   // as the device: nothing to save
  return s_sim_pending_mode >= 0 ? s_sim_pending_mode : s_sim_mode;
}
void kiss_seed_stage_mode(int m) {
  s_sim_pending_mode = (m == WSEED_MODE_AMNESIC || m == WSEED_MODE_SD)
                     ? m : WSEED_MODE_KEEP;
}
int kiss_seed_set_mode(int m) {
  s_sim_pending_mode = -1;
  s_sim_mode = (m == WSEED_MODE_AMNESIC || m == WSEED_MODE_SD)
             ? m : WSEED_MODE_KEEP;
  if (s_sim_mode == WSEED_MODE_AMNESIC) s_sim_has_seed = 0;
  return 0;
}
// The desktop store is a plain file, so at-rest encryption is off: the FLASH
// note reads as the unencrypted (steering) copy in the sim, matching a normal
// beta device.
//
// The screen-walk sim always runs the beta lane. The settable version of this
// lives in main/kiss_seed.c, which is what the unit test binary links.
// SWITCHABLE, because a hardcoded 0 means one of two renders never happens.
// The storage chooser tints the KEEP row's subline amber only while this is
// false, so pinning it here made the warned state the only state any gate had
// ever seen -- and the unwarned one, which every device with flash encryption
// on will show, unrendered.
static int s_sim_flash_enc;
// The stub carries the lock state the device reads (kiss_seed.h): 0 OFF,
// 1 ENCRYPTED, 2 LOCKED. The walk poses 1, which is what its 1 always meant:
// a rehearsal board, encrypted and still open over the cable.
int kiss_seed_flash_lock_state(void) { return s_sim_flash_enc; }
int kiss_seed_flash_encrypted(void)
{
  return s_sim_flash_enc >= KISS_FLASH_ENCRYPTED;
}

// The screen walk creates seeds through the same funnel the device uses, so it
// reaches the entropy note. RAM here: the walk is one process and there is no
// boot for it to survive.
// SIM_ENT_NOTE=1 starts the walk with a flagged seed, which is the only way the
// overlap gate ever renders the second chip on the recovery words page. Without
// it the walk creates clean seeds and the widest version of that chip line --
// two self sizing chips beside each other, in 21 locales -- is never measured.
static int s_sim_ent_note = -1;
// How the seed was made, RAM only. The walk creates through camera + taps, so
// it sets itself the way the device would; SIM_SEED_SRC forces one of the other
// values so the screens for a dice, a drawn or an imported seed get rendered
// without walking every creation path twice.
static int s_sim_seed_src = -1;
void kiss_seed_set_source(int v) { s_sim_seed_src = v; }
int kiss_seed_source(void) {
  if (s_sim_seed_src < 0) {
    const char *e = getenv("SIM_SEED_SRC");
    s_sim_seed_src = (e && *e) ? atoi(e) : 0;   /* WSEED_SRC_NONE */
  }
  return s_sim_seed_src;
}

void kiss_seed_set_entropy_note(int v) { s_sim_ent_note = v; }
int kiss_seed_entropy_note(void) {
  if (s_sim_ent_note < 0) {
    const char *e = getenv("SIM_ENT_NOTE");
    s_sim_ent_note = (e && *e && *e != '0') ? 2 /* WD_Q_UNEVEN */ : 0;
  }
  return s_sim_ent_note;
}
// The two storage verdicts that are not success, forced one at a time. The
// real transaction and its edge cases live in kiss_seed.c and are covered by
// kisstest; what the screens need is the one distinction between them, which
// is whether the destination became durable. A failure leaves the mode alone.
// A cleanup completes the move and then reports the copy it could not remove,
// so the screen must say "changed, with a warning" and never "not changed".
static int s_sim_move_rc;
int kiss_seed_move_to(int m) {
  const int forced = s_sim_move_rc;
  s_sim_move_rc = 0;
  if (m != WSEED_MODE_KEEP && m != WSEED_MODE_SD &&
      m != WSEED_MODE_AMNESIC)
    return WSEED_ERR_INVALID;
  if (m == s_sim_mode) return WSEED_OK;
  if (forced && forced != WSEED_ERR_CLEANUP) return forced;
  if ((m == WSEED_MODE_SD || s_sim_mode == WSEED_MODE_SD) &&
      !s_sim_sd_present)
    return WSEED_ERR_SD_MISSING;
  if (!s_sim_has_seed && !s_sim_has_pending) return WSEED_ERR_NO_SEED;

  if (m == WSEED_MODE_AMNESIC) {
    if (!s_sim_has_pending) {
      snprintf(s_sim_pending, sizeof s_sim_pending, "%s", s_sim_seed);
      s_sim_has_pending = 1;
    }
    s_sim_has_seed = 0;
  } else {
    if (s_sim_has_pending)
      snprintf(s_sim_seed, sizeof s_sim_seed, "%s", s_sim_pending);
    s_sim_has_seed = 1;
    s_sim_has_pending = 0;
  }
  s_sim_pending_mode = -1;
  // The fake card carries the sealed file exactly while the mode says it
  // should. This stub steers screens, and CARD INFO's sealed row reads the
  // card rather than the mode -- without the file the "present" render could
  // never exist. Written before the mode flips so the row is never ahead of
  // the file it reports.
  if (m == WSEED_MODE_SD && s_sim_mode != WSEED_MODE_SD)
    platform_sd_write(SDSEED_FILENAME, (const uint8_t *)"sealed", 6);
  else if (m != WSEED_MODE_SD && s_sim_mode == WSEED_MODE_SD)
    platform_sd_delete(SDSEED_FILENAME);
  s_sim_mode = m;
  return forced ? forced : WSEED_OK;
}
void kiss_seed_forget(void) {
  s_sim_temp = 0;
  memset(s_sim_temp_words, 0, sizeof s_sim_temp_words);
  if (s_sim_mode == WSEED_MODE_AMNESIC) s_sim_has_pending = 0;
}
// Enough of the real reader to drive the walk. This runs on the far side of a
// password now: an opened envelope's plaintext is either raw entropy or a text
// mnemonic, and the KEF stub below hands back the latter. The numeric SeedQR
// shape is not a plaintext and is refused here as it is in the firmware.
int kiss_seed_from_plaintext(const char *data, size_t len, char *out, size_t n) {
  if (out && n) out[0] = 0;
  if (!data || !out || len == 0) return -1;
  if (len == 16 || len == 32) {                 // raw BIP39 entropy
    int words = len == 16 ? 12 : 24;
    size_t o = 0;
    for (int w = 0; w < words && o + 12 < n; w++)
      o += (size_t)snprintf(out + o, n - o, "%s%s", w ? " " : "", SIM_WORDS[w % 24]);
    return 0;
  }
  {   // a mnemonic is 12 or 24 words; anything else is not a seed
    int words = 1;
    for (size_t i = 0; i < len; i++) if (data[i] == ' ') words++;
    if ((words == 12 || words == 24) && len + 1 <= n) {
      snprintf(out, n, "%.*s", (int)len, data);
      return 0;
    }
  }
  return -1;
}
// KEF crypto seam. The envelope half (kiss_kef.c) is REAL in this build, so
// the stub emits a header the same kef_parse the restore router runs will
// accept; only the cipher is faked. Password "kef" is the one that opens.
#include "kiss_kef.h"
int kiss_kef_seal_seed(const char *mnemonic, const char *password,
                       size_t pass_len, uint8_t *out, size_t out_cap,
                       size_t *out_len, char id_hex_out[9]) {
  (void)mnemonic; (void)password; (void)pass_len;
  snprintf(id_hex_out, 9, "73C5DA0A");
  size_t h = kef_emit_header(out, out_cap, (const uint8_t *)id_hex_out, 8,
                             KEF_VERSION_AES_GCM, KEF_ITER_STORED);
  if (!h || h + 32 > out_cap) return -1;
  for (int i = 0; i < 32; i++) out[h + i] = (uint8_t)(0x5a ^ i);
  *out_len = h + 32;                    // iv12 + ct16 + tag4 shaped payload
  return 0;
}
// The general seal (the encrypted passphrase QR uses it): same faked cipher,
// real header, the caller's own ID.
int kiss_kef_seal(const uint8_t *id, size_t id_len, const char *password,
                  size_t pass_len, const uint8_t *plain, size_t plain_len,
                  uint8_t *out, size_t out_cap, size_t *out_len) {
  (void)password; (void)pass_len; (void)plain; (void)plain_len;
  size_t h = kef_emit_header(out, out_cap, id, id_len, KEF_VERSION_AES_GCM,
                             KEF_ITER_STORED);
  if (!h || h + 32 > out_cap) return -1;
  for (int i = 0; i < 32; i++) out[h + i] = (uint8_t)(0xa5 ^ i);
  *out_len = h + 32;
  return 0;
}
// The passphrase envelope: the real name (tag and seed fingerprint), so the
// restore router meets the same header a device made one carries.
int kiss_kef_seal_pass(const uint8_t seed_fp[4], const char *password,
                       size_t pass_len, const char *passphrase, size_t pp_len,
                       uint8_t *out, size_t out_cap, size_t *out_len) {
  (void)passphrase;
  if (!pp_len) return -1;
  char id[KEF_PASS_ID_LEN + 1];
  snprintf(id, sizeof id, KEF_PASS_TAG "%02X%02X%02X%02X",
           seed_fp[0], seed_fp[1], seed_fp[2], seed_fp[3]);
  return kiss_kef_seal((const uint8_t *)id, KEF_PASS_ID_LEN, password,
                       pass_len, NULL, 0, out, out_cap, out_len);
}
int kiss_kef_open(const char *password, size_t pass_len, const uint8_t *env,
                  size_t env_len, uint8_t *plain, size_t plain_cap,
                  size_t *plain_len) {
  if (plain && plain_cap) plain[0] = 0;
  if (plain_len) *plain_len = 0;
  kef_env_t e;
  if (kef_parse(env, env_len, &e) != 0 || !kef_can_open(e.version))
    return -1;
  if (pass_len != 3 || memcmp(password, "kef", 3) != 0) return -1;
  size_t o = 0;
  for (int w = 0; w < 12 && o + 12 < plain_cap; w++)
    o += (size_t)snprintf((char *)plain + o, plain_cap - o, "%s%s",
                          w ? " " : "", SIM_WORDS[w % 24]);
  *plain_len = o;                       // a text mnemonic the seed stub takes
  return 0;
}

int kiss_seed_word(int i, const char **out) {
  *out = SIM_WORDS[i % 24];
  return 0;
}
int kiss_seed_suggest(const char *prefix, const char *out[], int n) {
  int found = 0;
  for (int i = 0; i < 24 && found < n; i++)
    if (strncmp(SIM_WORDS[i], prefix, strlen(prefix)) == 0)
      out[found++] = SIM_WORDS[i];
  return found;
}
// mirrors main/kiss_seed.c (the shipped, unit-tested one)
int kiss_seed_diff_word(const char *typed, const char *stored) {
  const char *a = typed, *b = stored;
  while (*a == ' ') a++; while (*b == ' ') b++;
  for (int idx = 0;; idx++) {
    const char *ae = a; while (*ae && *ae != ' ') ae++;
    const char *be = b; while (*be && *be != ' ') be++;
    size_t al = (size_t)(ae - a), bl = (size_t)(be - b);
    if (al == 0 && bl == 0) return -1;
    if (al != bl || strncmp(a, b, al) != 0) return idx;
    a = ae; b = be; while (*a == ' ') a++; while (*b == ' ') b++;
  }
}

// network seam: kiss_settings + the verify screen read it (no kiss_crypto.c
// in the sim, so the real setter lives here as a plain flag)
static int s_sim_testnet = 1;   // mirror KISS_NET_DEFAULT_TESTNET: fresh = testnet
static int s_sim_net = KISS_NET_TESTNET;   // which of the two test networks it says
// What the last kiss_psbt_load() said, so kiss_psbt_details() can agree with
// it. Two stubs describing one transaction differently is a fixture that
// makes a correct screen look broken.
static uint32_t s_sim_n_in = 1;
static uint64_t s_sim_in_sats = 100000;
void kiss_set_network(int net) { s_sim_net = net; s_sim_testnet = net != KISS_NET_MAIN; }
int kiss_testnet(void) { return s_sim_testnet; }
int kiss_network(void) { return s_sim_net; }
const char *kiss_net_name_of(int net)
{
  return net == KISS_NET_MAIN   ? "MAINNET"
       : net == KISS_NET_SIGNET ? "SIGNET"
                                : "TESTNET";
}
const char *kiss_net_name(void) { return kiss_net_name_of(s_sim_net); }
static int s_sim_script;
void kiss_set_script(int s) { s_sim_script = s; }
int kiss_script(void) { return s_sim_script; }

// step-4 session seams: plausible-looking fakes so the Receive/Export screens render
static int s_sim_decoy;
static int s_sim_card;
static int s_sim_prepared_decoy;
static char s_sim_prep_pass[64], s_sim_sess_pass[64];
// ...and the seed words it was opened from, the way the device's key is a
// function of both: the backup check compares typed words against these.
static char s_sim_prep_words[256], s_sim_sess_words[256];
int kiss_session_prepare(const char *passphrase) {
  s_sim_prepared_decoy = !(passphrase && passphrase[0]);
  snprintf(s_sim_prep_pass, sizeof s_sim_prep_pass, "%s", passphrase ? passphrase : "");
  snprintf(s_sim_prep_words, sizeof s_sim_prep_words, "%s",
           s_sim_has_pending ? s_sim_pending : s_sim_has_seed ? s_sim_seed : "");
  return 0;
}
static uint32_t s_sim_gen;
static int s_sim_live;
uint32_t kiss_session_generation(void) { return s_sim_gen; }
int kiss_session_activate_prepared(void) {
  s_sim_gen++;
  s_sim_live = 1;
  s_sim_decoy = s_sim_prepared_decoy;
  memcpy(s_sim_sess_pass, s_sim_prep_pass, sizeof s_sim_sess_pass);
  memcpy(s_sim_sess_words, s_sim_prep_words, sizeof s_sim_sess_words);
  return 0;
}
void kiss_session_discard_prepared(void) { s_sim_prepared_decoy = 0; }
// A stand-in master xpub: a function of the seed words and passphrase, as
// the device's is, so the YubiKey's passphrase backup can match or not.
static int sim_xpub(const char *words, const char *pass, char *out, size_t n) {
  if (!out || n < 16) return -1;
  uint32_t h = 5381;
  for (const char *p = words; *p; p++) h = h * 33 ^ (uint8_t)*p;
  h = h * 33 ^ '|';
  for (const char *p = pass; *p; p++) h = h * 33 ^ (uint8_t)*p;
  snprintf(out, n, "xpubsim%08x", (unsigned)h);
  return 0;
}
int kiss_session_xpub(char *out, size_t n) {
  return s_sim_live ? sim_xpub(s_sim_sess_words, s_sim_sess_pass, out, n) : -1;
}
int kiss_session_prepared_xpub(char *out, size_t n) {
  return sim_xpub(s_sim_prep_words, s_sim_prep_pass, out, n);
}
int kiss_session_open(const char *passphrase) {
  int rc = kiss_session_prepare(passphrase);
  return rc == 0 ? kiss_session_activate_prepared() : rc;
}
void kiss_session_close(void) {
  s_sim_gen++;
  s_sim_live = 0;
  s_sim_decoy = 0;
  s_sim_card = 0;
  kiss_seed_forget();          // real kiss_crypto.c does the same on lock
}
int kiss_session_decoy(void) { return s_sim_decoy; }
// A Satochip card session, as the walk opens one through USE ANYWAY: no
// passphrase, the fake fingerprint of the empty one, and every private-key
// door refused the way kiss_crypto.c refuses them.
int kiss_session_open_card(void) {
  s_sim_live = 1;
  s_sim_card = 1;
  s_sim_decoy = 0;
  s_sim_sess_pass[0] = 0;
  s_sim_sess_words[0] = 0;
  return 0;
}
int kiss_session_card(void) { return s_sim_card; }
// The device reads the fingerprint off the key the session holds; here the
// session is a remembered passphrase, so it is the same fake by the same rule.
int kiss_session_fingerprint(unsigned char out[4]) {
  return kiss_fingerprint(s_sim_sess_pass, out);
}
// ...and the same for the key prepared BESIDE it, which is what the backup
// rehearsal compares against. The stub keeps the prepared passphrase, so a
// wrong answer produces a different fake fingerprint exactly as the device
// produces a different real one.
int kiss_session_prepared_fingerprint(unsigned char out[4]) {
  return kiss_fingerprint(s_sim_prep_pass, out);
}
// The whole key compared, which here is the whole remembered passphrase, and
// the seed's own fingerprint with it.
int kiss_session_passphrase_check(const char *passphrase, unsigned char fp[4]) {
  memset(fp, 0, 4);
  if (!s_sim_live || s_sim_card || !passphrase || !passphrase[0]) return 1;
  if (strcmp(passphrase, s_sim_sess_pass) != 0) return 4;
  return kiss_fingerprint(NULL, fp);
}
// Typed words and a passphrase against the whole open key: here the key is
// the remembered words and passphrase, so it is both compared.
int kiss_session_words_check(const char *words, const char *passphrase) {
  if (!s_sim_live || s_sim_card || !words || !s_sim_sess_words[0]) return 1;
  if (strcmp(words, s_sim_sess_words) != 0) return 4;
  return strcmp(passphrase ? passphrase : "", s_sim_sess_pass) == 0 ? 0 : 4;
}
int kiss_session_live(void) { return s_sim_live; }
// The refusal switch: a locked session refuses every derivation at once. The
// refusal renders were introduced by fixes to five screens that used to encode
// the failure string into their QRs; without this switch the sim derives
// forever and those branches join the states nothing renders.
static int s_sim_session_locked;
int kiss_session_address(int change, unsigned int index, char *out, unsigned long len) {
  if (s_sim_session_locked) return -1;
  if (s_sim_script == 2)                 // legacy 1.../m...
    snprintf(out, len, "%c%s%02u", s_sim_testnet ? 'm' : '1',
             "K3n7xPq2wDeRfGh9jLmNoPqRsTuV", (change * 50 + index) % 100u);
  else if (s_sim_script == 1)            // nested 3.../2...
    snprintf(out, len, "%c%s%02u", s_sim_testnet ? '2' : '3',
             "J8k4tYp6wA1zX3cV5bN7mQ9rS2dF", (change * 50 + index) % 100u);
  else
    snprintf(out, len, "%s1qcr8te4kr609gcawutmrza0j4xv80jy8z3%c%02u",
             s_sim_testnet ? "tb" : "bc", change ? 'c' : 'q', index % 100u);
  return 0;
}
// ---- the address validator, which is the one stub that had to stop guessing --
//
// THE FIXTURES ARE ONLY AS HONEST AS THIS FUNCTION. Every other seam in this
// file fakes a thing the walk photographs; this one fakes a JUDGEMENT, and the
// walk publishes the judgement as a caption. The device runs the string
// through libwally. This read the first three characters and the length, so
// "bc1qnotmineatall..." was a mainnet address here and a malformed string
// there -- o and i are not in the bech32 alphabet -- and two captures spent
// their lives under each other's names with nothing able to notice.
//
// So the bech32 families are checked FOR REAL now, checksum and all. The
// silent payment half needs no stub at all: sp_address_network in kiss_sp.c is
// already the device's own code and is already linked here.
//
// WHAT IS STILL A STUB, said plainly rather than left to be discovered: base58
// stays on the leading character and the length, because a real one needs
// sha256d over the payload and this file has no address encoder. A made-up
// "1..." of the right length still passes as mainnet. Bech32 is what the
// product shows and what every fixture uses, so that is where the honesty was
// bought; a base58 fixture is still worth checking by hand.
//
// The addresses kiss_session_address hands out above are still synthetic and
// would fail this. That is safe for exactly one reason, and it is worth
// writing down because it is what makes the pair consistent: ownership is
// answered by strcmp against those same synthetic strings BEFORE the verify
// screen asks about validity, so a derived address never reaches this
// function. A fixture that is not ours does, and that one has to be real.
#include "kiss_sp.h"                    // sp_address_network: the device's own
#define SIM_BECH32M_CONST 0x2bc830a3u
static uint32_t sim_b32_step(uint32_t chk, uint8_t v) {
  uint8_t top = (uint8_t)(chk >> 25);
  chk = ((chk & 0x1ffffffu) << 5) ^ v;
  if (top & 1)  chk ^= 0x3b6a57b2u;
  if (top & 2)  chk ^= 0x26508e6du;
  if (top & 4)  chk ^= 0x1ea119fau;
  if (top & 8)  chk ^= 0x3d4233ddu;
  if (top & 16) chk ^= 0x2a1462b3u;
  return chk;
}

// BIP173 and BIP350: a segwit address under this hrp, with the checksum
// constant its witness version calls for -- 1 for v0, bech32m for v1 and up.
static int sim_segwit_ok(const char *addr, const char *hrp) {
  static const char CS[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
  size_t hl = strlen(hrp);
  if (strncmp(addr, hrp, hl) != 0 || addr[hl] != '1') return 0;
  const char *data = addr + hl + 1;
  size_t n = strlen(data);
  if (n < 7 || n > 71) return 0;                 // 6 checksum + at least one
  uint32_t chk = 1;
  for (size_t i = 0; i < hl; i++) chk = sim_b32_step(chk, (uint8_t)(hrp[i] >> 5));
  chk = sim_b32_step(chk, 0);
  for (size_t i = 0; i < hl; i++) chk = sim_b32_step(chk, (uint8_t)(hrp[i] & 0x1f));
  int ver = -1;
  for (size_t i = 0; i < n; i++) {
    const char *p = strchr(CS, data[i]);
    if (!p) return 0;                            // includes b, i, o and '1'
    uint8_t v = (uint8_t)(p - CS);
    if (i == 0) ver = v;
    chk = sim_b32_step(chk, v);
  }
  if (ver < 0 || ver > 16) return 0;
  return chk == (ver == 0 ? 1u : SIM_BECH32M_CONST);
}

int kiss_address_validate(const char *addr) {
  if (!addr || !*addr) return WADDR_INVALID;
  // The real one, from the firmware, checksum and BIP352 padding included.
  int spnet = sp_address_network(addr);
  if (spnet)
    return spnet == (s_sim_testnet ? 2 : 1) ? WADDR_CURRENT_NETWORK
                                            : WADDR_WRONG_NETWORK;
  if (sim_segwit_ok(addr, "tb"))
    return s_sim_testnet ? WADDR_CURRENT_NETWORK : WADDR_WRONG_NETWORK;
  if (sim_segwit_ok(addr, "bc"))
    return s_sim_testnet ? WADDR_WRONG_NETWORK : WADDR_CURRENT_NETWORK;
  size_t alen = strlen(addr);
  int base58_len = alen >= 26 && alen <= 35;     // still a guess: see above
  int test_addr = base58_len && (addr[0] == 'm' || addr[0] == 'n' || addr[0] == '2');
  int main_addr = base58_len && (addr[0] == '1' || addr[0] == '3');
  if (!test_addr && !main_addr) return WADDR_INVALID;
  return (test_addr == !!s_sim_testnet) ? WADDR_CURRENT_NETWORK
                                        : WADDR_WRONG_NETWORK;
}
int kiss_session_sp_address(char *out, unsigned long len) {
  if (s_sim_session_locked || s_sim_card) return -1;
  snprintf(out, len, "%s", s_sim_testnet
    ? "tsp1qqdpels3srq45dlezqvk20t3dlueftry6p5thc7msjm0s6jm3g84jzq5rxzzunfck6d45va2jcqxk429agt3e4klf3vzmcgp3zqthryhhqgnz4k3n"
    : "sp1qqfqnnv8czppwysafq3uwgwvsc638hc8rx3hscuddh0xa2yd746s7xqh6yy9ncjnqhqxazct0fzh98w7lpkm5fvlepqec2yy0sxlq4j6ccc3h6t0g");
  return 0;
}
// Stage B scan-key export: the real strings kisstest pins against embit
// (sp_test_scan_export), so the sim lays out exactly what the device shows.
static int s_sim_sp_export_fail;   // see the failure stop in the walk
int kiss_session_sp_scan_export(char *out, unsigned long len) {
  if (s_sim_sp_export_fail || s_sim_card) return -1;
  snprintf(out, len, "%s", s_sim_testnet
    ? "sp([73c5da0a/352h/1h/0h]tspscan1q8pjcdy7qzlzxl44chw2tsanvzg7dtwhkqf3nsvzmdavls2ekl8qq9qesshy6w9knddr825kqp442302zuwddh6vtqk7zqvgszace9aczgnuqn3)"
    : "sp([73c5da0a/352h/0h/0h]spscan1q0rnl6lft0gkpg4nsn528qgdpytfdej40atdqgrxpqqsg8c5r8vys973ppv7y5c9cphgkzm6g4efmhhcdkazt87ggxwz3pruphc9vkkxxhtvyag)");
  return 0;
}
int kiss_session_bw_export(char *out, unsigned long len) {
  snprintf(out, len, "[73c5da0a/84'/%d'/0']zpub6rFR7y4Q2AijBEqTUquhVz398htDFrt"
                     "ymD9xYYfG1m4wAcvPhXNfE3EfH1r1ADqtfSdVCToUG868RvUUkgDKf31"
                     "mGDtKsAYz2oz2AGutZYs", s_sim_testnet ? 1 : 0);
  return 0;
}
int kiss_session_descriptor(char *out, unsigned long len) {
  if (s_sim_session_locked) return -1;
  snprintf(out, len, "wpkh([73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuy"
                     "vz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhL"
                     "v1VMrjPC7PW6V/<0;1>/*)");
  return 0;
}

// The ecash spend signer (main/kiss_ecash.c needs libwally): the export is
// the dev seed's real one, which kisstest pins, and a review answers from the
// request's own shape. A request with "REFUSE" in it is refused the way a
// request locked to somebody else's key is, so the walk can stand on both.
#include "kiss_ecash.h"
int kiss_session_ecash_export(char *out, unsigned long len) {
  if (s_sim_session_locked || s_sim_card) return -1;
  snprintf(out, len, "[73c5da0a/129373h/10h/0h/0h]xpub6FM96Ez4YLB6nhCrMpWfXCRsV4M"
                     "nJ2YtihMsm9yn8hkLWDUWbYQyTBa8iHrEcTGF98DpWtZ5141R5S4tbpTvrGd"
                     "Ata3X9qEbBkmhz4vy4Ge");
  return 0;
}
static bool s_sim_ecash_kept;
int kiss_ecash_review(const char *req, size_t len, kiss_ecash_summary_t *sum) {
  memset(sum, 0, sizeof *sum);
  s_sim_ecash_kept = false;
  if (s_sim_session_locked || s_sim_card) return KISS_ECASH_E_LOCKED;
  if (memmem(req, len, "REFUSE", 6)) return KISS_ECASH_E_NOT_OURS;
  snprintf(sum->mint, sizeof sum->mint, "https://testnut.cashu.space");
  snprintf(sum->unit, sizeof sum->unit, "sat");
  sum->counter = 0; sum->n_in = 1; sum->n_out = 6; sum->n_change = 3;
  sum->leaving = 21; sum->change = 42;
  s_sim_ecash_kept = true;
  return KISS_ECASH_OK;
}
int kiss_ecash_sign_reviewed(char *reply, size_t cap) {
  if (!s_sim_ecash_kept) return KISS_ECASH_E_NOTHING;
  s_sim_ecash_kept = false;
  snprintf(reply, cap, "{\"v\":1,\"hash\":\"eaf2d5b39982e74a52e7316dfc5d08e56313744abeb64dae5c31af8cea735717\","
                       "\"sig\":\"5c0ee909c2e12df8e75955fa48c89fe63f0eca101c0005fce76ea15eb967d99a"
                       "a46dc70bde3d4967aefb8f36e133994eaf3f7c5d6a9232721ed8f8d288830f64\"}");
  return KISS_ECASH_OK;
}
void kiss_ecash_review_clear(void) { s_sim_ecash_kept = false; }

// The message signer (main/kiss_msgsign.c). Its parser is the device's own and
// is linked here; the two calls that need keys are stood in for, as every
// signer is. The path rule below is the transaction signer's in short (kisstest
// holds the real one to it), the address is this file's stand-in for that
// path, and the signature is the dev seed's real one for "hello" at
// m/84h/0h/0h/0/0, which kisstest pins.
#include "kiss_msgsign.h"
int kiss_msg_review(const char *txt, size_t len, kiss_msg_review_t *rv) {
  const uint32_t Hd = 0x80000000u;
  kiss_msg_req_t rq;
  memset(rv, 0, sizeof *rv);
  int rc = kiss_msg_parse(txt, len, &rq);
  if (rc != KISS_MSG_OK) return rc;
  const uint32_t pur = rq.path[0] - Hd;
  const int shape = rq.path[0] >= Hd && (pur == 44 || pur == 49 || pur == 84) &&
                    rq.path[2] == Hd && rq.path[3] <= 1 && rq.path[4] < Hd;
  if (!shape || rq.path[1] != Hd + (s_sim_testnet ? 1u : 0u))
    return shape && rq.path[1] == Hd + (s_sim_testnet ? 0u : 1u)
               ? KISS_MSG_E_NETWORK : KISS_MSG_E_PATH;
  if (s_sim_session_locked || s_sim_card) return KISS_MSG_E_LOCKED;
  const int keep = s_sim_script;
  s_sim_script = pur == 44 ? 2 : pur == 49 ? 1 : 0;
  kiss_session_address((int)rq.path[3], rq.path[4], rv->address, sizeof rv->address);
  s_sim_script = keep;
  rv->purpose = pur;
  rv->change = (int)rq.path[3];
  rv->index = rq.path[4];
  rv->msg = rq.msg;
  rv->msg_len = rq.msg_len;
  rv->generation = kiss_session_generation();
  return KISS_MSG_OK;
}
int kiss_msg_sign(const char *txt, size_t len, const kiss_msg_review_t *shown,
                  char *sig, size_t cap) {
  kiss_msg_review_t now;
  if (sig && cap) sig[0] = 0;
  if (!shown || !sig || cap < KISS_MSG_SIG_LEN) return KISS_MSG_E_INTERNAL;
  int rc = kiss_msg_review(txt, len, &now);
  if (rc != KISS_MSG_OK) return rc;
  if (now.generation != shown->generation || now.index != shown->index ||
      now.change != shown->change || strcmp(now.address, shown->address) != 0)
    return KISS_MSG_E_CHANGED;
  snprintf(sig, cap, "IHODzjDtbbZLWluvnq8qLvCqPlmNT/ixmuu4V4o5jB/nViqfiht9fHFcs1hPu"
                     "+7I9MZnibGk2HS7Sy0cvcykcs4=");
  return KISS_MSG_OK;
}

// step-5 seams: no libwally in the sim, so fake the PSBT layer with the same
// numbers the desktop test fixture uses. A file whose content contains "STOP"
// renders the blocked verify screen (so the sim can show both states).
// (step 6's qr_transport + cUR are REAL in the sim — only the camera is faked,
// by injecting decoded strings via kiss_scan_inject.)
#include "kiss_psbt.h"
#include "kiss_scan.h"
#include "osd_strips.h"   // the scan states the walk sets
#include "qr_transport.h"
#include <string.h>
static bool s_sim_payee_known;
bool kiss_payee_seen(const char *dest) {
  return s_sim_payee_known && dest && strstr(dest, "bc1qcr8") != NULL;
}
void kiss_payee_mark(const char *dest) { (void)dest; }
void kiss_payee_wipe(void) { s_sim_payee_known = false; }
void kiss_payee_persist_session(void) {}
void kiss_payee_forget_session(void) {}
// The burst brackets kiss_sign.c wraps around its marks. The sim's store is
// a bool, so there is nothing to batch; they exist so the link does.
void kiss_payee_batch_begin(void) {}
void kiss_payee_batch_end(void) {}

static uint32_t s_sim_locktime;   // what the last load said, for the details stub
static bool s_sim_foreign1;       // a shared send: input 1 is the other signer's
static bool s_sim_share_only;     // ...and this pass only adds our share
static uint32_t s_sim_rel_blocks; // and the BIP68 age it asked for, if any
int kiss_psbt_load(const uint8_t *bytes, size_t len, wpsbt_summary_t *s) {
  memset(s, 0, sizeof *s);
  s->testnet = s_sim_testnet != 0;
  s->net     = (uint8_t)s_sim_net;
  s->purpose = s_sim_script == 2 ? 44 : s_sim_script == 1 ? 49 : 84;
  s->n_in = 1; s->n_out = 2;
  s->in_sats = 100000; s->send_sats = 60000; s->change_sats = 39000; s->fee_sats = 1000;
  s->est_vsize = 141; s->fee_rate_x10 = 70; s->rbf = true;
  snprintf(s->outs[0].addr, sizeof s->outs[0].addr,
           "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu");
  s->outs[0].sats = 60000;
  snprintf(s->outs[1].addr, sizeof s->outs[1].addr,
           "bc1q8c6fshw2dlwun7ekn9qwf37cu2rn755upcp6el");
  // branch 1: the change half of the wallet, which is what makes the row read
  // CHANGE (YOURS) rather than RECEIVE (YOURS). A fixture that left it zero
  // would photograph the other label on every frame of the sign walk.
  s->outs[1].sats = 39000; s->outs[1].is_change = true; s->outs[1].branch = 1;
  if (len >= 7 && memmem(bytes, len, "NOTMINE", 7)) {
    // The ownership refusal WITH both halves of the compare present: this
    // signer's own fingerprint against the one the coordinator wrote into
    // input 0. The screen frames the two and says what a difference can mean,
    // so the fixture has to make them actually differ -- an in0_fp copied from
    // our_fp would render two identical codes under a verdict saying they are
    // not, which is the one frame this stop exists to catch.
    kiss_ui_last_fp(s->our_fp);
    memcpy(s->in0_fp, "\xEC\x5A\x45\x95", 4);
    s->in0_keypaths = 1;
    s->status = WPSBT_STOP;
    snprintf(s->reason, sizeof s->reason, "input is not this wallet's");
  } else if (len >= 6 && memmem(bytes, len, "NOKEYS", 6)) {
    // The same refusal reached the other way: a coordinator that sent no
    // derivation at all, so nothing was compared and the screen must not
    // claim a mismatch. One card, a different sentence.
    kiss_ui_last_fp(s->our_fp);
    s->in0_keypaths = 0;
    s->status = WPSBT_STOP;
    snprintf(s->reason, sizeof s->reason, "input is not this wallet's");
  } else if (len >= 5 && memmem(bytes, len, "FINAL", 5)) {
    // An input that arrives finished: a sentence of its own.
    s->status = WPSBT_STOP;
    snprintf(s->reason, sizeof s->reason, "input is already final");
  } else if (len >= 5 && memmem(bytes, len, "SHASH", 5)) {
    // A refusal stop_body has no answer for, which is nearly all of them. The
    // screen behind it is the two facts and no instruction.
    s->status = WPSBT_STOP;
    snprintf(s->reason, sizeof s->reason, "sighash is not ALL");
  } else if (len >= 4 && memmem(bytes, len, "STOP", 4)) {
    s->status = WPSBT_STOP;
    snprintf(s->reason, sizeof s->reason, "input amount unverifiable");
  } else if (len >= 3 && memmem(bytes, len, "FEE", 3)) {
    // mirrors kiss_psbt.c's high-fee caution so the sim can show it
    s->send_sats = 4000; s->fee_sats = 57000; s->outs[0].sats = 4000;
    s->fee_rate_x10 = 4042;
    s->status = WPSBT_CAUTION;
    s->caution_flags = WPSBT_C_HIGHFEE;
    snprintf(s->reason, sizeof s->reason,
             "unusually high fee - check it before signing");
  } else if (len >= 6 && memmem(bytes, len, "SHARE", 5)) {
    // A silent payment paid together with another signer (BIP375 per input
    // shares): input 0 ours, input 1 the other signer's, the silent payment
    // output carrying the whole amount, our change and theirs. "SHAREONLY"
    // is the pass that only adds our share, anything else the one that signs.
    const bool only = memmem(bytes, len, "SHAREONLY", 9) != NULL;
    s->n_in = 2; s->n_out = 3; s->n_sp = 1;
    s->n_foreign_in = 1; s->own_in_sats = 60000;
    s->in_sats = 110000; s->send_sats = 54800; s->change_sats = 54800;
    s->fee_sats = 400; s->est_vsize = 200; s->fee_rate_x10 = 20;
    s->outs[0].is_sp = true; s->outs[0].sats = 10000;
    snprintf(s->outs[0].addr, sizeof s->outs[0].addr,
             "tsp1qqfaysl7pn7mknpmmsapdd6sczx8ncnnjk84gcm0xq2n66jjpm0sxsqmpuxc7nhj7gt9jqplhef2tncx40mgnjw8664kn7x09w5f63l8q8ymd0lna");
    s->outs[1].sats = 54800; s->outs[1].is_change = true; s->outs[1].branch = 1;
    snprintf(s->outs[2].addr, sizeof s->outs[2].addr,
             "tb1qnyvhh6xcutx6rcsl3a4zjzwhepcq28d4j3fhrv");
    s->outs[2].sats = 44800;
    s->share_only = only;
    s->status = WPSBT_CAUTION;
    s->caution_flags = WPSBT_C_SHARED;
    snprintf(s->reason, sizeof s->reason, "%s",
             only ? "share only: nothing is signed in this step"
                  : "shared send: some inputs are another signer's");
  } else if (len >= 4 && memmem(bytes, len, "SPAY", 4)) {
    // BIP375 silent payment send: out0 is the tsp1 destination the signer
    // derived + verified on-device (renders badge + note + ~117-char address)
    s->n_sp = 1;
    s->outs[0].is_sp = true;
    s->outs[0].sats = 60000;
    snprintf(s->outs[0].addr, sizeof s->outs[0].addr,
             "tsp1qqfaysl7pn7mknpmmsapdd6sczx8ncnnjk84gcm0xq2n66jjpm0sxsqmpuxc7nhj7gt9jqplhef2tncx40mgnjw8664kn7x09w5f63l8q8ymd0lna");
  } else if (len >= 4 && memmem(bytes, len, "MANY", 4)) {
    // Five recipients and a change: more than the panel can show at once, which
    // is the only shape that exercises the read-to-the-end gate. Every stub
    // above this one has exactly ONE recipient, so the gate was invisible to
    // the walk and would have shipped as a no-op nobody could see.
    s->n_out = 6;
    s->in_sats = 100000; s->send_sats = 60000; s->change_sats = 39000;
    for (int i = 0; i < 5; i++) {
      snprintf(s->outs[i].addr, sizeof s->outs[i].addr,
               "bc1q%02d8te4kr609gcawutmrza0j4xv80jy8z306fyu", i);
      s->outs[i].sats = 12000;
      s->outs[i].is_change = false;
    }
    snprintf(s->outs[5].addr, sizeof s->outs[5].addr,
             "bc1q8c6fshw2dlwun7ekn9qwf37cu2rn755upcp6el");
    s->outs[5].sats = 39000; s->outs[5].is_change = true;
    s->outs[5].branch = 1;
    // A locktime that binds, on the one fixture whose header is otherwise
    // uncrowded: the badge has to be visible somewhere the walk photographs.
    s->locktime = 5127853; s->lock_binds = true;
  } else if (len >= 5 && memmem(bytes, len, "UNPRV", 5)) {
    // A two-input spend whose amounts were declared and not proved: the shape
    // BlueWallet and Sparrow over QR send. A CAUTION with one row to accept,
    // and the fee strand reads FEE (UNVERIFIED) for as long as it is set.
    s->n_in = 2; s->n_in_addr = 2; s->n_out = 2;
    s->n_unproven_in = 2;
    s->in_sats = 200000; s->send_sats = 150000; s->change_sats = 48000;
    s->fee_sats = 2000; s->fee_rate_x10 = 95; s->est_vsize = 209;
    s->outs[0].sats = 150000; s->outs[0].is_change = false;
    snprintf(s->outs[0].addr, sizeof s->outs[0].addr,
             "bc1qm52k4nv8ffkz7mvd3sjn54khce6mua7l7p9c8x");
    s->outs[1].sats = 48000; s->outs[1].is_change = true; s->outs[1].branch = 1;
    snprintf(s->outs[1].addr, sizeof s->outs[1].addr,
             "bc1q9h6yzs2lhk0lkhm3exu4f0w3dkdtdfvq6qzr8w");
    s->status = WPSBT_CAUTION;
    s->caution_flags = WPSBT_C_UNVERIFIED_AMT;
    snprintf(s->reason, sizeof s->reason, "input amounts not verified");
  } else if (len >= 5 && memmem(bytes, len, "MERGE", 5)) {
    // A consolidation: twenty coins swept to one address, nothing back. Above
    // WPSBT_MERGE_INS so the coins-linked caution always fires, and above
    // WPSBT_MAX_INS so kiss_psbt_details can only hold sixteen of them -- which
    // is what makes the group's count and total come from the summary rather
    // than from the rows the graph can see.
    // Twenty coins, fourteen addresses: six of them are pairs already sitting
    // on a shared address. The two numbers being different is the point -- the
    // caution names the fourteen, because the six were joined the day the
    // address was handed out twice and this transaction reveals nothing new
    // about them.
    s->n_in = 20; s->n_in_addr = 14; s->n_out = 1;
    s->in_sats = 4210000; s->send_sats = 4200000; s->change_sats = 0;
    s->fee_sats = 10000; s->fee_rate_x10 = 24; s->est_vsize = 4166;
    s->outs[0].sats = 4200000; s->outs[0].is_change = false;
    snprintf(s->outs[0].addr, sizeof s->outs[0].addr,
             "bc1qm52k4nv8ffkz7mvd3sjn54khce6mua7l7p9c8x");
    s->status = WPSBT_CAUTION;
    s->caution_flags = WPSBT_C_MERGE_INS;
    snprintf(s->reason, sizeof s->reason,
             "many coins spent at once - they are linked forever");
  } else if (len >= 6 && memmem(bytes, len, "GARBLE", 6)) {
    // A file on the card that this device cannot read at all. The refusal was
    // the only sign screen the walk never opened, so its copy and its geometry
    // were unphotographed -- and it is the screen a new owner is most likely to
    // meet, because it is what a wrong export or a truncated write produces.
    return -1;
  } else if (len >= 5 && memmem(bytes, len, "COMBO", 5)) {
    // Every caution at once: proves the summary + WHY card stack up. FIVE rows
    // is the most the row page can ever draw, so this is the fixture that says
    // whether a full stack still clears WT_CONTENT_BOTTOM: 88 + 5*56 + 4*4 is
    // 384 against 398, and the 4px gap exists for exactly this row. It was
    // four for a while -- unproven amounts became a STOP and took the fifth
    // row with them, since a STOP ends the screen instead of joining it. The
    // gap-limit caution is what put the row back, and this comment said FOUR
    // for a whole commit after the fixture below started setting five.
    s->n_in = WPSBT_MERGE_INS;
    s->n_in_addr = WPSBT_MERGE_INS;      // five coins, five addresses: at the bar
    s->send_sats = 3000; s->fee_sats = 800; s->change_sats = 200;
    s->outs[0].sats = 3000; s->outs[1].sats = 200; s->in_sats = 4000;
    s->fee_rate_x10 = 570;
    s->status = WPSBT_CAUTION;
    s->outs[1].index = 99999;            // change parked past the scan window
    s->outs[1].gap_floor = WPSBT_GAP_INDEX;  // no change inputs below it
    // A locktime, on the most crowded header the walk reaches: signed
    // badge, network, caution count. This is the frame that says whether the
    // badge stands down instead of landing on the title.
    s->locktime = 5127853; s->lock_binds = true;
    s->caution_flags = WPSBT_C_HIGHFEE | WPSBT_C_DUST_INPUT |
                       WPSBT_C_DUST_CHANGE | WPSBT_C_MERGE_INS |
                       WPSBT_C_GAP_CHANGE;
    snprintf(s->reason, sizeof s->reason, "unusually high fee, tiny coins");
  }
  // SIM_BIG puts amounts at the edges of the accepted range on the plain
  // payment fixture, so a walk can photograph whether every digit survives:
  // "101" a 10 BTC fee on a 101 BTC send, "10k" a single 10 000 BTC coin,
  // "max" a single 21M BTC coin, "maxfee" a fee of 11M BTC. Off by default.
  const char *big = getenv("SIM_BIG");
  if (big && len >= 16 && memcmp(bytes, "fake-psbt-binary", 16) == 0) {
    uint64_t in = 0, fee = 0, send = 0;
    if (!strcmp(big, "101"))    { in = 11100000000ull;      fee = 1000000000ull;      send = 10100000000ull; }
    if (!strcmp(big, "10k"))    { in = 1000000000000ull;    fee = 1000000000ull;      send = 900000000000ull; }
    if (!strcmp(big, "max"))    { in = 2100000000000000ull; fee = 1000000000ull;      send = 2000000000000000ull; }
    if (!strcmp(big, "maxfee")) { in = 2100000000000000ull; fee = 1100000000000000ull; send = 999999999999000ull; }
    if (in) {
      s->in_sats = in; s->fee_sats = fee; s->send_sats = send;
      s->change_sats = in - fee - send;
      s->outs[0].sats = send; s->outs[1].sats = s->change_sats;
      s->fee_rate_x10 = wpsbt_rate_x10(fee, s->est_vsize);
      // ...and the caution the verifier would raise on these numbers, so the
      // frames carry the caution bar the firmware would draw.
      if (wpsbt_fee_share_high(s) || s->fee_rate_x10 > WPSBT_HIGH_RATE_X10) {
        s->status = WPSBT_CAUTION;
        s->caution_flags |= WPSBT_C_HIGHFEE;
        snprintf(s->reason, sizeof s->reason,
                 "unusually high fee - check it before signing");
      }
    }
  }
  s_sim_n_in = s->n_in;
  s_sim_in_sats = s->in_sats;
  s_sim_foreign1 = s->n_foreign_in != 0;
  s_sim_share_only = s->share_only;
  s_sim_locktime = s->locktime;
  s_sim_rel_blocks = s->rel_blocks_max;
  return 0;
}
int kiss_psbt_details(wpsbt_details_t *d) {
  memset(d, 0, sizeof *d);
  // n_total > n_in exercises the many-inputs header (S_D_MANYIN_FMT) with a
  // 2-digit count: the longest formatted line in the whole sign flow (ja is
  // ~140 bytes) and the exact case that used to truncate in buf[128]
  // Five inputs, proven states mixed, so the page draws BOTH per-input marks
  // (a tick beside a coin a previous transaction vouched for, an eye-slash in
  // WARN beside one only claimed) AND overflows its viewport, which is what
  // keeps the always-on scrollbar honest: past two inputs the list must not
  // look like it ends at the fold.
  //
  // The count comes from the summary the walk actually loaded. It used to be a
  // flat 5 whatever was on screen, which was invisible while the details page
  // was the only reader -- but the bundle graph draws one strand per input
  // beside a caption counting s_sum.n_in, so a stub that disagreed with itself
  // put five coins under the words "SPENDING 1 OF YOUR COINS". A fixture may
  // not be the thing that makes a screen look wrong.
  //
  // S_D_MANYIN_FMT needs n_total > n_in, which no fixture reaches yet; the
  // twenty-input one arrives with the elision and restores it.
  // Carried from the loaded summary, not fixed at zero: the badge on the verify
  // screen and the DETAILS deck's own row are the same fact, and a stub that
  // disagreed with itself put "locktime 0" one tap under "BLOCK 5127853".
  d->version = 2; d->locktime = s_sim_locktime; d->txid_final = true;
  d->n_total = s_sim_n_in ? s_sim_n_in : 1;
  d->n_in = d->n_total > WPSBT_MAX_INS ? WPSBT_MAX_INS : d->n_total;
  snprintf(d->txid, sizeof d->txid, "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08");
  // Amounts that sum to the summary's in_sats, so the strands have real
  // proportions to draw and the elided total has a true number to state. The
  // spread GROWS -- each coin takes two thirds of an even share and the last
  // one takes the remainder -- because a set of equal strands would hide
  // whether wt_strand_px is doing anything at all.
  uint64_t left = s_sim_in_sats, n = d->n_in;
  for (uint32_t i = 0; i < d->n_in; i++) {
    memset(d->ins[i].txid, "abcdefghijklmnop"[i], 64);
    d->ins[i].txid[64] = 0;
    uint64_t take = (i + 1 == d->n_in) ? left : (left * 2) / (3 * (n - i));
    if (!take) take = 1;
    d->ins[i].vout = i; d->ins[i].sats = take;
    left -= take;
    d->ins[i].purpose = 84; d->ins[i].change = 0; d->ins[i].index = i;
    d->ins[i].proven = (i == 0);   // the fold hides unproven coins: scroll
  }
  if (s_sim_foreign1 && d->n_in > 1) {
    d->ins[1].foreign = true; d->ins[1].purpose = 0; d->ins[1].index = 0;
  }
  if (s_sim_rel_blocks && d->n_in) {
    d->ins[0].rel_kind = WPSBT_REL_BLOCKS; d->ins[0].rel_age = s_sim_rel_blocks;
  }
  return 0;
}
// One shot, so the walk can reach SIGN FAILED without a second fixture. The
// real refusal is a libwally call returning nothing -- a key that does not own
// an input, a sighash it will not produce -- and none of that can be staged
// from a stub that has no wally behind it.
static int s_sim_sign_fails;
int kiss_psbt_sign(uint8_t *out, size_t out_len, size_t *written) {
  if (s_sim_sign_fails) { s_sim_sign_fails = 0; return -1; }
  size_t n = out_len < 220 ? out_len : 220;
  memset(out, 0xAB, n); *written = n;
  return 0;
}
// The share only exit of a shared silent payment send. Same bytes as the sign
// stub: the screens after it are the ones a signature takes, and the real
// function is covered in kisstest.
int kiss_psbt_share(uint8_t *out, size_t out_len, size_t *written) {
  size_t n = out_len < 220 ? out_len : 220;
  memset(out, 0xAB, n); *written = n;
  return 0;
}
// The real fingerprint (sha256 over the signature bytes) needs wally; the sim
// links none, same as the sign stub above. A tiny deterministic hash gives the
// walk a stable, plausible code to render. kisstest covers the real function.
int kiss_psbt_sig_fingerprint(const uint8_t *b, size_t len, char out[9]) {
  if (!b || !out) return -1;
  // A share only pass carries no signature, and the real function finds none.
  if (s_sim_share_only) return -1;
  unsigned long h = 2166136261UL;
  for (size_t i = 0; i < len; i++) { h ^= b[i]; h *= 16777619UL; }
  static const char HEX[] = "0123456789abcdef";
  for (int k = 0; k < 8; k++) out[k] = HEX[(h >> (28 - 4 * k)) & 0xf];
  out[8] = 0;
  return 0;
}
// No wally here either: decline, and the QR screen sends the stub's bytes
// whole, exactly as it did before the device learned to trim. kisstest
// covers the real copy.
int kiss_psbt_export_copy(const uint8_t *b, size_t len, uint8_t *out, size_t cap,
                          size_t *written) {
  (void)b; (void)len; (void)out; (void)cap;
  if (written) *written = 0;
  return -1;
}
void kiss_psbt_free(void) {}

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px) {
  long a = (long)(area->x2 - area->x1 + 1) * (area->y2 - area->y1 + 1);
  g_flush_px += a; g_flush_n++; if (a > g_flush_max) g_flush_max = a;
  uint16_t *p = (uint16_t *)px;
  for (int y = area->y1; y <= area->y2; y++)
    for (int x = area->x1; x <= area->x2; x++, p++)
      if (x >= 0 && x < HRES && y >= 0 && y < VRES) g_fb[y * HRES + x] = *p;
  lv_display_flush_ready(disp);
}

static void meas_reset(void) { g_flush_px = 0; g_flush_n = 0; g_flush_max = 0; }
static void meas_report(const char *tag, int frames) {
  long per = g_flush_px / (frames > 0 ? frames : 1);
  printf("[render] %-6s %ld px/frame (%.0f%% screen) | %ld flushes (%.1f/frame) | max flush %ld px (%.0f%% screen)\n",
         tag, per, 100.0 * per / (HRES * VRES),
         g_flush_n, (double)g_flush_n / (frames > 0 ? frames : 1),
         g_flush_max, 100.0 * g_flush_max / (HRES * VRES));
}

// Frame sequence capture, for the one thing in this repo that a screenshot
// cannot show: the game turning into a signer.
//
// README.md has always described the gesture in prose beside two static frames,
// the menu and the wallet home, which is a picture of the start and a picture
// of the end with the entire pitch missing from between them. So the walk that
// already draws KISS on the menu records what it draws, every LVGL tick,
// straight from the same framebuffer the screenshots come from.
//
// Deliberately not save(): these are not walk checkpoints. Routing them through
// save() would add ~90 stops to sim/overlapcheck.c and ~90 pairs to
// tools/check_sim_taps.py, which compares consecutive frames and would object
// that a stroke in progress looks like the stroke before it. Both are right to
// object; a mid animation frame is not a settled screen and has no business
// being measured as one.
static int g_seq_on, g_seq_n;
static void save_seq(void);

// Every screen on the firmware chain ARRIVES: the trade block, each line and
// each rule animate in, and the last rule is still drawing at 662ms. 60 frames
// is 960ms, the first count that photographs a settled page rather than one
// mid flight -- at 20 the rules were simply absent from the frame, in every
// locale, and nothing said so.
//
// It lives up here because the page is photographed from TWO places and only
// one of them knew the number. Reached from SETTINGS the frame was taken 128ms
// in: the headline had arrived, its body was still at opacity zero and the
// remedy row had not started, so sim_settings_fw shipped a screen with one
// line on it and the "cannot be checked" state looked like a screen with no
// explanation. It is the same fault the comment above records at 20 frames.
#define FW_SETTLE 60

static unsigned long g_pumped;      // frames so far, for pump_phase
static void pump(int frames) {
  g_pumped += (unsigned long)(frames > 0 ? frames : 0);
  for (int i = 0; i < frames; i++) {
    lv_tick_inc(16);
    lv_timer_handler();
    if (g_seq_on) save_seq();
  }
}

// A stretch of walk added between stops shifts every later press against the
// input poll, which comes round every three frames, and the walk after it
// photographs a different moment (see the note after the routing block).
// Ending such a stretch here pads it to a whole number of polls.
static void pump_phase(unsigned long since) {
  pump((int)((3 - (g_pumped - since) % 3) % 3));
}

// SIM_LANG=<code> (en, de, es-MX, ...) renders the whole walk in that language
// and prefixes every frame: /tmp/sim_de_login.ppm etc. NVS is stubbed in the
// sim, so the env var is the only language input.
static const char *g_lang_code;

// SIM_ACCENT=<name> (MONO, GREEN, CYPHERPINK, ORANGE) starts the walk in that
// theme. The walk itself still visits the theme dots near the end and leaves on
// MONO, which is deliberate: this only decides what the other ~160 stops are
// wearing. Added for the ROLE check in sim/overlapcheck.c, which asks whether
// an element carries an accent and a status colour at once and therefore has
// nothing to look at until an accent is actually selected.
static int g_walk_accent = WT_ACC_MONO;   // what the walk set out wearing
static void sim_pick_accent(void) {
  const char *a = getenv("SIM_ACCENT");
  if (!a || !*a) return;
  for (int i = 0; i < WT_ACC_N; i++) {
    wt_accent_set(i);
    if (strcmp(wt_accent_name(), a) == 0) { g_walk_accent = i; return; }
  }
  wt_accent_set(WT_ACC_MONO);
  fprintf(stderr, "unknown SIM_ACCENT %s\n", a);
  exit(1);
}

#ifdef OVERLAPCHECK
void oc_check(const char *tag);   // sim/overlapcheck.c
int  oc_report(void);
int  oc_selftest(void);
#endif

// RGB565 framebuffer to a binary P6 PPM. Shared by the walk's checkpoints and
// by the animation capture, so both are literally the same pixels.
//
// THIS is where the flip is applied, and not in flush_cb, because g_fb is the
// CANVAS and the PPM is the glass. obj_has_ink reads g_fb by an object's own
// canvas coordinates to prove a control is actually painting something, and
// ctrl_for calls it before every tap the walk makes by name -- so a reflected
// g_fb would have the walk looking for ink in the opposite corner of the
// screen from the control it just found in the tree. A 180 of the picture is
// the index read backwards, which is the whole of it (kiss_board.h).
static bool write_ppm(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  const bool flip = kiss_flip_get();
  fprintf(f, "P6\n%d %d\n255\n", HRES, VRES);
  for (int i = 0; i < HRES * VRES; i++) {
    uint16_t c = g_fb[flip ? HRES * VRES - 1 - i : i];
    unsigned char r = ((c >> 11) & 0x1F) * 255 / 31;
    unsigned char g = ((c >> 5) & 0x3F) * 255 / 63;
    unsigned char b = (c & 0x1F) * 255 / 31;
    fputc(r, f); fputc(g, f); fputc(b, f);
  }
  fclose(f);
  return true;
}

// A frame that is deliberately NOT settled. Written straight to disk rather
// than through save(), because a save() is a checkpoint every gate then
// questions -- and a page mid transition is exactly what the comment above
// save_seq refuses to hand them: rows part faded and still travelling, which
// overlapcheck would read as thirty boxes sharing pixels and check_sim_taps
// as a frame that failed to change. It is a picture for a person to look at.
static void shot_raw(const char *name) {
#ifdef OVERLAPCHECK
  (void)name;
#else
  char p[192];
  lv_refr_now(NULL);
  write_ppm(kiss_sim_path(p, sizeof p, name));
#endif
}

static int g_walk_fails;

static void save(const char *path) {
  char lp[384];
  lv_refr_now(NULL);   // saved frames always reflect every pending invalidation
  // Every stop is a screen the gates get to question, so this is the one place
  // that can honestly say a screen was covered. See wt_sim_uncaptured.
  wt_sim_capture();
#ifdef OVERLAPCHECK
  // The overlap gate reuses this walk rather than keeping a second copy that
  // would drift from it. Every stop the walk saves is a settled screen, which
  // is where a layout question belongs, so any frame added here is checked
  // without anyone having to remember. No image is written in gate builds.
  //
  // Called before the language prefix goes on, so the gate sees the same frame
  // name in all 21 locales and its per-frame rules stay comparable.
  oc_check(path);
  return;
#endif
  // The frames land under KISS_SIM_TMP too, and this is the one place they all
  // pass through -- 333 of the /tmp literals in this file are save() calls, so
  // rewriting here is the whole of it. The locale prefix goes on in the same
  // breath it always did.
  int qr_stop = strncmp(path, "/tmp/sim_qr_out", 15) == 0;
  if (strncmp(path, "/tmp/", 5) == 0) {
    if (g_lang_code && strncmp(path, "/tmp/sim_", 9) == 0)
      snprintf(lp, sizeof lp, "%s/sim_%s_%s", kiss_sim_root(), g_lang_code,
               path + 9);
    else
      snprintf(lp, sizeof lp, "%s/%s", kiss_sim_root(), path + 5);
    path = lp;
  }
  // An export QR stop's text goes beside its frame, and any older copy goes
  // first, so a text file can never outlive the frame it describes.
  // tools/check_sim_qr.py reads the frame with zxing-cpp and holds it against
  // that text.
  char qp[400];
  size_t pl = strlen(path);
  int qr_side = qr_stop && pl > 4 && strcmp(path + pl - 4, ".ppm") == 0;
  if (qr_side) {
    snprintf(qp, sizeof qp, "%.*s.qr.txt", (int)(pl - 4), path);
    remove(qp);
  }
  if (write_ppm(path)) printf("wrote %s\n", path);
  if (qr_side) {
    static char txt[4096];
    int n = wt_sim_qr_texts(txt, sizeof txt);
    FILE *f = n > 0 ? fopen(qp, "w") : NULL;
    if (!f || fputs(txt, f) < 0 || fclose(f) != 0) {
      printf("FAIL: no QR text written beside %s\n", path);
      g_walk_fails++;
    }
  }
}

// One numbered frame of an animation, straight out of the same framebuffer,
// plus where the finger was when it was taken.
//
// The finger is the whole reason the path file exists. Recording the gesture
// proved that the device draws NOTHING while it is being made: the menu idles,
// its stars twinkle, and 56 frames later the signer is simply there. That is
// the security property working as designed, and it also means a recording of
// the screen alone shows a jump cut and teaches nobody where to draw. So the
// touch coordinates are written beside the frames and tools/gen_docs_shots.py
// traces them onto the picture as an annotation, from this data rather than
// from a second copy of the stroke table that would drift the first time a
// coordinate moved.
//
// English only: the frames become a single GIF in the README, and 21 sets of
// them would be 21 copies of a wordless gesture. Silent, because ~90 "wrote"
// lines would bury the walk's own output.
static void save_seq(void) {
  char path[320];
#ifdef OVERLAPCHECK
  // The gate builds run this same walk, one of them per accent. Without this
  // they would overwrite the captured frames with whatever theme they were
  // sweeping, and the next gen_docs_shots.py would quietly build the README's
  // GIF in ORANGE.
  return;
#endif
  if (g_lang_code) return;
  lv_refr_now(NULL);
  snprintf(path, sizeof path, "%s/sim_reveal_%03d.ppm", kiss_sim_root(),
           g_seq_n);
  if (!write_ppm(path)) return;

  char pp[192];
  FILE *p = fopen(kiss_sim_path(pp, sizeof pp, "sim_reveal_path.txt"),
                  g_seq_n ? "a" : "w");
  if (p) {
    fprintf(p, "%d %d %d %d\n", g_seq_n, g_tx, g_ty, (int)g_pressed);
    fclose(p);
  }
  g_seq_n++;
}

void sim_home_status(const char *msg);   // main.c (SIMULATOR): bottom-center status slot

// Every scripted point is written on the wide canvas and lands on this board's
// through the same SX/SY the screens are laid out with, so one script drives
// both boards. A control sits at SX(x); a tap at SX(x + 20) is inside it by
// the same margin it was on the wide board, less a pixel of floor.
// The folded address, as the kit draws it on this board: the 3.5in keeps the
// prefix block and the two lit tail blocks and nothing else (wt_addr_short).
#define ADDR_FOLD(pfx, blk, mid, tail) \
  (KISS_NARROW ? pfx "  \xE2\x80\xA6  " tail : pfx " " blk "  \xE2\x80\xA6  " mid " " tail)
static void touch(int x, int y) { g_tx = SX(x); g_ty = SY(y); g_pressed = true; post_touch(); }
// A point already on THIS board's canvas: one read off a control's coords, or
// composed from WT_ constants, which are scaled where they are defined.
static void touch_at(int x, int y) { g_tx = x; g_ty = y; g_pressed = true; post_touch(); }

// Does any label on the live screen contain this text? The verify screen is the
// one place in the app where a missing string is a security defect rather than
// a cosmetic one, and a saved frame cannot say "the address is absent" -- it
// looks like a perfectly tidy screen that simply does not mention where the
// coins are going. So the walk asks the object tree directly.
// Spangroups too, and the address is one: wt_addr_spans splits it into a muted
// head and an accented tail, so no single label ever holds the whole string.
// Concatenating the spans is the only way to ask "is the address on screen".
// The first descendant carrying a flag, for the accent propagation checks.
static lv_obj_t *find_flagged(lv_obj_t *o, uint32_t flag) {
  if (!o) return NULL;
  if (lv_obj_has_flag(o, flag)) return o;
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *r = find_flagged(lv_obj_get_child(o, i), flag);
    if (r) return r;
  }
  return NULL;
}

// The scrolling container under a point, if there is one. A drag stop needs to
// read the scroll offset back to prove the finger moved the list rather than
// tapping a row -- and asserting on a frame cannot tell those apart, because a
// list that did not move looks exactly like one with nothing below the fold.
static int find_label_text(lv_obj_t *o, const char *needle) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return 0;
  if (lv_obj_check_type(o, &lv_label_class)) {
    const char *t = lv_label_get_text(o);
    if (t && strstr(t, needle)) return 1;
  }
  if (lv_obj_check_type(o, &lv_spangroup_class)) {
    char joined[512];
    size_t n = 0;
    uint32_t ns = lv_spangroup_get_span_count(o);
    for (uint32_t i = 0; i < ns && n + 1 < sizeof joined; i++) {
      const char *t = lv_span_get_text(lv_spangroup_get_child(o, (int32_t)i));
      if (!t) continue;
      n += (size_t)snprintf(joined + n, sizeof joined - n, "%s", t);
      if (n >= sizeof joined) n = sizeof joined - 1;
    }
    joined[n] = 0;
    if (strstr(joined, needle)) return 1;
    // The kit's prebreak wraps a spangroup by turning a space into '\n', so
    // a sentence that wraps in one locale and not another must still match.
    for (size_t i = 0; i < n; i++) if (joined[i] == '\n') joined[i] = ' ';
    if (strstr(joined, needle)) return 1;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
    if (find_label_text(lv_obj_get_child(o, i), needle)) return 1;
  return 0;
}

// Exact-label counterpart for state captions. Some caption values deliberately
// share their English with diagram chips (PASSPHRASE is both), so must_show's
// global duplicate-key guard correctly refuses them even when the live screen
// has only the one caption whose state the walk needs to pin.
static int find_label_exact(lv_obj_t *o, const char *needle) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return 0;
  if (lv_obj_check_type(o, &lv_label_class)) {
    const char *t = lv_label_get_text(o);
    if (t && strcmp(t, needle) == 0) return 1;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
    if (find_label_exact(lv_obj_get_child(o, i), needle)) return 1;
  return 0;
}

// CUT SHORT BY THE KIT, as opposed to absent. LV_LABEL_LONG_DOT rewrites the
// label's own text -- LVGL sets the cut letters aside and writes three dots in
// their place -- so a word longer than its lane in one translation is
// "ENKEL SK..." in the tree, and a lookup by the whole word finds nothing.
//
// A head of at least four bytes, FOLLOWED BY THE DOTS. The dots are what make
// four bytes safe where must_show's half-needle head needs eight: a bare
// prefix could be any label on the screen, a prefix the kit has visibly cut
// short can only be a word that did not fit its lane.
static bool label_draws_cut(const char *t, const char *needle) {
  size_t lt = t ? strlen(t) : 0, ln = strlen(needle);
  if (lt < 4 + 3 || strcmp(t + lt - 3, "...") != 0) return false;
  const size_t head = lt - 3;
  return head < ln && strncmp(t, needle, head) == 0;
}

static lv_obj_t *find_label_cut(lv_obj_t *o, const char *needle) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
  if (lv_obj_check_type(o, &lv_label_class) &&
      label_draws_cut(lv_label_get_text(o), needle))
    return o;
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *r = find_label_cut(lv_obj_get_child(o, i), needle);
    if (r) return r;
  }
  return NULL;
}

// A folded address that can be pressed. The DETAILS output rows carry one each
// and their y moves with everything above them, so a locale whose fact rows run
// taller pushes the list down and a hard coded tap lands on background. That is
// the derail det_chip already exists for, and it bit again here: the tap at
// (200, 300) opened nothing in fourteen locales, while the needle checking it
// had worked -- "bc1qcr 8te4" -- matched the FOLD still showing on the page
// underneath. A spurious pass, from a prefix the two renderings share.
//
// Found by what it is instead: the address spangroups are the only clickable
// ones on the page. The needle is kept so a future page with a clickable
// spangroup of some other kind cannot silently take its place.
static int find_label_text(lv_obj_t *o, const char *needle);
static lv_obj_t *find_click_addr(lv_obj_t *o, const char *needle) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
  if (lv_obj_check_type(o, &lv_spangroup_class) &&
      lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) &&
      find_label_text(o, needle))
    return o;
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *r = find_click_addr(lv_obj_get_child(o, i), needle);
    if (r) return r;
  }
  return NULL;
}

// The 8-hex-char fingerprint string, the one value that identifies a wallet.
// Both the fingerprint screen and the setup warning show it in a value card;
// the walk reads it off one to prove the other names the same wallet. No
// other label on either screen is exactly eight hex digits.
static lv_obj_t *find_hex8(lv_obj_t *o) {
  lv_obj_t *f;
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
  if (lv_obj_check_type(o, &lv_label_class)) {
    const char *t = lv_label_get_text(o);
    if (t && strlen(t) == 8) {
      int hex = 1;
      for (int i = 0; i < 8; i++) {
        char c = t[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) { hex = 0; break; }
      }
      if (hex) return o;
    }
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    f = find_hex8(lv_obj_get_child(o, i));
    if (f) return f;
  }
  return NULL;
}
// What IS on the screen, when what should be is not. A bare "no label contains
// the address" says nothing about whether the walk landed on the wrong screen,
// the right screen with the wrong numbers, or a screen that never finished
// building -- and those want three different fixes.
//
// This exists because the walk has been seen failing these checks
// nondeterministically: on 2026-08-07, four runs from a byte identical starting
// state gave 0, 3, 7 and 7 failures, and it has never been reproduced since
// (61 consecutive clean runs across idle, ASan, three allocator modes and CPU
// contention). Whatever it is, it is rare and it is not going to be caught by
// staring at the code, so the next occurrence has to explain itself.
static void dump_labels(lv_obj_t *o, int depth, int *budget) {
  if (*budget <= 0) return;
  if (lv_obj_check_type(o, &lv_label_class)) {
    const char *t = lv_label_get_text(o);
    if (t && *t) { printf("      %*s\"%s\"\n", depth, "", t); (*budget)--; }
  } else if (lv_obj_check_type(o, &lv_spangroup_class)) {
    uint32_t ns = lv_spangroup_get_span_count(o);
    printf("      %*s<spangroup %u>", depth, "", (unsigned)ns);
    for (uint32_t i = 0; i < ns; i++) {
      const char *t = lv_span_get_text(lv_spangroup_get_child(o, (int32_t)i));
      if (t) printf(" \"%s\"", t);
    }
    printf("\n");
    (*budget)--;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
    dump_labels(lv_obj_get_child(o, i), depth + 1, budget);
}

// The firmware screen's done_cb rebuilds Settings. The auto-lock teardown must
// NOT fire it: Settings rebuilt under a locked device is the whole of the
// recovery-words leak. Counted, not screenshotted, because what leaked was a
// live object and every frame of it looked correct.
static int g_fw_done_fired;
static void sim_fw_done_cb(void) { g_fw_done_fired++; }
// A needle that cannot fail honestly. must_show asserts on tr(SOME_KEY), and if
// that English value is ALSO the value of another key, the assertion passes
// whenever EITHER screen is up. That is not hypothetical: restore/chooser
// asserted W_NEW_T, W_CHOOSE_NEW carries the same words in English, and the
// walk opened the wrong screen and reported success -- in twenty locales. Only
// French, where the two differ, said anything.
//
// The 21-locale sweep used to be what caught this class, by accident. The gates
// are English-only while the UI is being rebuilt, so the check has to be too,
// and this one is better than the accident was: it names the ambiguity instead
// of waiting for a locale where it happens to bite.
// CASE is a Latin luxury. Several pairs here are one word written twice --
// H_TILE_RECV "Receive" beside R_T "RECEIVE", G_FW_NEWER "newer" beside its
// LAMP "NEWER" -- because a tile is sentence case and a title is not. English
// keeps them apart by accident of shape; Japanese, Korean and Chinese have no
// upper case, so the same two keys land on one string and this check called it
// an ambiguity. It is not one: whichever of them the walk finds, it has found
// the thing it asked for. So the keys are only ambiguous when their ENGLISH
// says they are DIFFERENT things.
static int en_eq_fold(const char *a, const char *b) {
  for (; *a && *b; a++, b++) {
    unsigned char x = *a, y = *b;
    if (x >= 'A' && x <= 'Z') x += 32;
    if (y >= 'A' && y <= 'Z') y += 32;
    if (x != y) return 0;
  }
  return *a == *b;
}
static int needle_shared_by_two_keys(const char *s) {
  const char *const *en = i18n_tables[I18N_EN];
  int first = -1;
  for (int i = 0; i < STR_N; i++) {
    if (strcmp(tr(i), s) != 0) continue;
    if (first < 0) { first = i; continue; }
    if (!en_eq_fold(en[first], en[i])) return 1;
  }
  return 0;
}

static void must_show(const char *what, const char *needle) {
  if (needle_shared_by_two_keys(needle)) {
    printf("FAIL: %s: needle \"%s\" is the English value of more than one key, "
           "so it passes on whichever screen shows either -- assert on "
           "something unique to this screen\n", what, needle);
    g_walk_fails++;
    return;
  }
  if (find_label_text(lv_screen_active(), needle)) return;
  // The dots first, because they need no length: a short word the kit cut
  // is as much a CUT finding as a sentence it cut, and the half-needle head
  // below is under its eight byte floor for ENKEL SKANNING.
  if (find_label_cut(lv_screen_active(), needle)) {
    printf("note: %s: \"%s\" is on the screen ELLIPSISED -- the kit cut it "
           "short, the needle passed on the head it drew, and the copy itself "
           "is a CUT finding\n", what, needle);
    return;
  }

  // ELLIPSISED, not absent? The kit pins captions, values and sub-lines to
  // their lanes with LONG_DOT, so in any locale whose word is longer than
  // English's the label on the glass is a PREFIX of this string plus dots.
  // The needle then finds nothing on a screen that drew perfectly, the walk
  // stops there, and every stop after it prints "clean" for a screen it never
  // reached: ten locales died that way on one firmware caption, and the sweep
  // they were part of measured nothing.
  //
  // So the head is tried before the failure is believed, and it is ONE
  // mechanism rather than a second kind of needle every call site has to
  // remember to use: the ones nobody has thought about are covered too. It is
  // not a pass in disguise -- the ellipsis is a real finding and CUT reports
  // it, with the lane it overflowed, as the copy problem it is. What this
  // stops is a length in one translation deciding whether the other twenty
  // get measured at all.
  //
  // Half the needle, and never under eight bytes: a short prefix would match
  // some other label eventually and turn a real absence into a note, which is
  // the one way this could be worse than the failure it replaces.
  {
    int n = (int)strlen(needle) / 2;
    if (n > 24) n = 24;
    if (n >= 8) {
      char head[64];
      while (n > 0 && ((unsigned char)needle[n] & 0xC0) == 0x80) n--;
      snprintf(head, sizeof head, "%.*s", n, needle);
      if (*head && find_label_text(lv_screen_active(), head)) {
        printf("note: %s: \"%s\" is on the screen ELLIPSISED -- the kit drew "
               "about \"%s\", the needle passed on that, and the copy itself "
               "is a CUT finding\n", what, needle, head);
        return;
      }
    }
  }
  printf("FAIL: %s: no label on screen contains \"%s\"\n", what, needle);
  // Only for the first failure of a run: six of these would bury the log, and
  // the first one is the one that says where the walk actually was.
  if (g_walk_fails == 0) {
    lv_obj_t *scr = lv_screen_active();
    int budget = 40;
    printf("      --- what the active screen actually holds (%u children) ---\n",
           (unsigned)lv_obj_get_child_count(scr));
    dump_labels(scr, 0, &budget);
    if (budget <= 0) printf("      ... (truncated at 40)\n");
    // And the picture, because the tree says what exists and the frame says
    // what the owner would have seen. NOT in gate builds: save() there is a
    // checkpoint call into the overlap gate, and a frame that only appears on
    // failing runs would be a stop the gate cannot compare against anything.
#ifndef OVERLAPCHECK
    save("/tmp/sim_walk_FAIL.ppm");
    printf("      --- frame written to /tmp/sim_walk_FAIL.ppm ---\n");
#endif
  }
  g_walk_fails++;
}

static void must_show_exact(const char *what, const char *needle) {
  if (find_label_exact(lv_screen_active(), needle)) return;
  printf("FAIL: %s: no label on screen equals \"%s\"\n", what, needle);
  g_walk_fails++;
}

// The inverse, and the routing test needs it: the property being pinned is that
// a passphrase keyboard is ABSENT, which is the whole deniability claim.
static void must_not_show(const char *what, const char *needle) {
  if (!find_label_text(lv_screen_active(), needle)) return;
  printf("FAIL: %s: screen shows \"%s\" and must not\n", what, needle);
  g_walk_fails++;
}
static void release(void) { g_pressed = false; post_touch(); }

// ---- SETTINGS, direction 1b: five section tabs ----------------------------
// Every tap into this page is expressed here rather than as thirty numbers
// scattered down the walk, because the page moved wholesale and a stale
// literal does not fail -- it lands on the background, the frame saves, and
// the frame is simply a copy of the one before it.
//
// The strip is 144px tabs on a 152 pitch from x=25, 46 tall at y=68, so tab i
// centres on (97 + 152i, 91). Rows are 60 tall on a 66 pitch from y=126, so
// row i centres on y = 156 + 66i; x=200 is the label lane and x=670 the value
// chip. Nothing floats over the page any more: a chip that wears the LOOP
// mark advances its value on every tap, so a pick is N taps on the SAME
// coordinate, and the one pick that opens a screen puts its options on the
// very same row grid.
enum { SET_SIGNER = 0, SET_SECURITY, SET_BACKUP, SET_DEVICE, SET_NOUNDO };
// The flex strip sizes each tab to its label, so a coordinate would only
// prove the English layout: the walk taps tabs by their STRINGS.
#define SET_TAB_Y          91
#define SET_ROW_Y(i)      (156 + 66 * (i))
#define SET_LABEL_X       200
#define SET_CHIP_X        670
// THIS DEVICE is not on the row grid: the facts card owns 104..200 and the
// card slot's own row sits at 232, 60 tall.
// THIS DEVICE is a five row def list now, not a card over one wide row: the
// page was a 96px block of font14 with 180px of empty glass under it. The
// card is the LAST row, and def rows are LANE/n tall from WT_LANE_Y.

// 50 frames, which is 800ms, and it is the only tap on this page that needs
// them: a tab change is the one thing SETTINGS animates. The last row of a
// group settles at 408ms, its value at 466 and the caution pulse at 756, so
// eight frames photographs a page mid flight -- rows part faded and still
// travelling, which every gate then measures as a settled screen and reports
// as thirty overlaps. Nothing else here is affected, because nothing else
// moves: the fresh open, every value chip's rebuild and every return from a
// screen a row opens all paint at rest by construction.
static void tap_str(int key, int hold, int settle);
static const int SET_TAB_KEY[] = { STR_I_TAB_SIGNER, STR_I_TAB_SECURITY,
                                   STR_I_TAB_BACKUP, STR_I_TAB_DEVICE,
                                   STR_I_SEC_NO_UNDO };
static void set_tab(int i)  { tap_str(SET_TAB_KEY[i], 3, 50); }
static void set_row(int i)  { touch(SET_LABEL_X, SET_ROW_Y(i)); pump(3); release(); pump(8); }
// The SETTINGS tabs are definition lists now -- n equal rows across the
// 114..398 lane (kiss_defrow.h) -- while the chooser screens a row opens
// stay on the 66px wide-row grid above. Two geometries, two helpers: aiming
// SET_ROW_Y at a def list lands row 2's tap on row 1 and the walk then
// photographs the wrong pick in silence, which is the exact derailment
// check_screen_coverage.py exists to catch.
// On the board's canvas already (WT_LANE_Y and WT_DEF_LANE are scaled), so
// its callers tap through touch_at.
#define SET_DEF_Y(n, i)  (WT_LANE_Y + (WT_DEF_LANE / (n)) * (i) + (WT_DEF_LANE / (n)) / 2)
static void def_row(int n, int i)
{
  touch_at(SX(SET_LABEL_X), SET_DEF_Y(n, i)); pump(3); release(); pump(8);
}
static void def_go(int n, int i)
{
  touch_at(SX(SET_CHIP_X), SET_DEF_Y(n, i)); pump(3); release(); pump(8);
}
static void def_cycle(int n, int row, int taps)
{
  for (int i = 0; i < taps; i++) def_go(n, row);
}
// The network row, driven BY STATE. Counting taps was wrong twice in this
// file: once when SIGNET joined the rotation and shifted every relative +2,
// and once because the excursion below assumed it started on MAINNET when the
// walk arrives on TESTNET -- so its "TESTNET" frame was signet, its "SIGNET"
// frame was mainnet, and TESTNET, the network every earlier stop runs on, was
// never photographed here at all. Three captions describing three chains, and
// the frames underneath them holding two.
//
// Nothing said so because both test networks answer to the same needle: the
// row's note is "not real bitcoin" on either one, which is the exact trap this
// excursion exists to photograph. So it asks the DEVICE which chain it is on
// and taps until the answer is the one wanted, or fails loudly. Same shape as
// the mainnet leg further down, which learned this first.
static void net_to(int want)
{
  for (int i = 0; i < 4 && kiss_network() != want; i++) def_go(3, 0);
  if (kiss_network() != want) {
    fprintf(stderr, "FAIL: network never reached %d (stuck on %d)\n",
            want, kiss_network());
    exit(1);
  }
}
// LANGUAGE on the band: its box is right-aligned to 512, so a tap near that
// right edge holds for any locale's name.
// The LANGUAGE action by its label, the active language's short native name
// (a hand copy of the shortening in kiss_settings.c's band). A fixed x found
// the action where a long name reaches, and missed the 3.5in's short 中文:
// the picker never opened and its cell tap landed on a settings row.
static void tap_label_exact(const char *txt);
static void band_lang(void)
{
  const int li = i18n_get_lang();
  const char *nat = i18n_lang_info(li)->native;
  const char *par = strstr(nat, " (");
  char shortname[24];
  size_t sn = par ? (size_t)(par - nat) : strlen(nat);
  if (sn >= sizeof shortname) sn = sizeof shortname - 1;
  memcpy(shortname, nat, sn);
  shortname[sn] = 0;
  tap_label_exact(shortname);
}
// THEME is not on the band any more -- it is the swatch and name in the chrome
// column, right-aligned to 752 above [ ? ], 10..50. 30 is its vertical middle.
// 740 is 12 inside the RIGHT edge, which is the pinned one: the box grows
// leftward as the theme's name gets longer, so its left edge and its swatch
// both travel and only this end holds in all four themes.
static void head_theme(void) { touch(740, 30); pump(3); release(); pump(8); }
// A cycle row: n taps on the one coordinate. Every tap rebuilds the page, so
// this is n whole renders and not a gesture -- which is exactly what a finger
// does to it.
// ---- RECOVERY WORDS, on the same chrome ---------------------------------
// Two groups instead of five, and the same geometry, so the same numbers work:
// the strip sits at y=68 and the rows on WT_WIDE_Y(i). The settle is the same
// 50 frames for the same reason -- a tab change is the one thing this page
// animates, and eight frames photographs it mid flight.
//
// The ENCRYPTED BACKUP row used to be reached by touch(650, 128), a raw
// coordinate three times over, because the row was wedged into whatever width
// the status chip beside it left. It is a group of its own now and the strip
// opens it.
enum { WORDS_PAPER = 0, WORDS_ENC };
// By the word, not by a pitch: the flex strip spreads its two tabs across
// the 620 lane, so there is no fixed x to aim at any more.
static void words_tab(int i)
{
  tap_str(i == WORDS_ENC ? STR_I_WTAB_ENC : STR_I_WTAB_PAPER, 3, 50);
}
static void words_row(int i) { touch(SET_LABEL_X, SET_ROW_Y(i)); pump(3); release(); pump(8); }


// ---- tapping an action by WHAT IT SAYS, not where it is ----------------------
//
// The walk used to aim 179 hardcoded coordinates at the action row, and that
// made every layout change a harness change: move a control and the tap aimed at
// it lands on background, the frame still saves, and the walk carries on
// photographing whatever happens to be on screen. Moving the exit to the other
// corner broke 69 taps in one commit, and each one had to be found by running
// the whole walk again to see where it went wrong.
//
// So a tap names its target. The string ID rather than the English text,
// because the same walk runs in ja and ru and the label is translated in both.
//
// Deliberately loud, and deliberately strict about AMBIGUITY: two visible actions
// reading DONE mean the walk cannot say which one it meant, and quietly picking
// one would be the same blind guess this exists to remove.
static lv_obj_t *s_hit;
static int       s_hits;
static lv_obj_t *s_bar_hit;
static int       s_bar_hits;
// Clickable is not the same as tappable. lv_obj_create hands out
// LV_OBJ_FLAG_CLICKABLE by default, so every plain container -- a wt_card, the
// column a histogram is drawn in -- is a clickable ancestor of whatever sits
// inside it. That is harmless while a walk asks for words nothing else says,
// and stops being harmless the moment it asks for "0": the per face count
// under a coin's first column reads "0" too, and its clickable ancestor is the
// card. So a literal lookup requires the ancestor to have an event handler
// WIRED to it -- which the key does, the "?" chip does, and a card never does.
static bool      s_wired_only;
// A second pass that also takes a label the kit cut short (label_draws_cut).
// Only ever asked after the exact pass found nothing, so it cannot turn one
// real control into an ambiguity with its own ellipsised neighbour.
static bool      s_cut_ok;

static void find_act(lv_obj_t *o, const char *txt)
{
    if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_check_type(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        size_t lt = t ? strlen(t) : 0, ln = strlen(txt);
        // Exact, or the icon form wt_icon_text composes: "<icon>  LABEL".
        // The two spaces are load bearing. A bare suffix test matched CAMERA
        // AUDIT when the walk asked for AUDIT, which reads as an ambiguity
        // between two real controls and is really one wrong match.
        const bool exact = t && lt >= ln && strcmp(t + (lt - ln), txt) == 0 &&
                           (lt == ln || (lt >= ln + 2 &&
                                         t[lt - ln - 1] == ' ' && t[lt - ln - 2] == ' '));
        const bool hit = exact || (s_cut_ok && label_draws_cut(t, txt));
        if (hit) {
            for (lv_obj_t *p = o; p; p = lv_obj_get_parent(p))
                if (lv_obj_has_flag(p, LV_OBJ_FLAG_CLICKABLE) &&
                    (!s_wired_only || lv_obj_get_event_count(p) > 0)) {
                    if (p != s_hit) { s_hit = p; s_hits++; }
                    // A label often appears twice: once on a content row that
                    // opens the thing, once on the action in the bar that
                    // does it. Every converted tap aimed at the bar, so the bar
                    // wins -- and only when it is unambiguous down there too.
                    lv_area_t a; lv_obj_get_coords(p, &a);
                    if ((a.y1 + a.y2) / 2 >= WT_CONTENT_BOTTOM && p != s_bar_hit) {
                        // LAST wins: LVGL paints in tree order, so the last
                        // match is the topmost, and the topmost is what a
                        // finger would land on. An explainer overlay can carry
                        // the same action as the screen underneath it -- both are
                        // real, and the one on top is the one being tapped.
                        s_bar_hit = p; s_bar_hits++;
                    }
                    break;
                }
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
        find_act(lv_obj_get_child(o, i), txt);
}

// The first accent-flagged lv_line under `o`. The change strand is the one
// object on the verify screen whose accent is a LINE colour, so it is what
// proves the walk of that channel actually runs.
static lv_obj_t *find_accent_line(lv_obj_t *o)
{
    if (lv_obj_check_type(o, &lv_line_class) &&
        lv_obj_has_flag(o, WT_FLAG_ACCENT))
        return o;
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *r = find_accent_line(lv_obj_get_child(o, i));
        if (r) return r;
    }
    return NULL;
}

// By LITERAL text rather than by translation key. Some controls carry a
// character instead of a word: the keypad's die faces are "1".."6" and a coin's
// sides are "0"/"1", which are the characters recorded into the SHA256 string,
// not copy, so tr() has no key for them. Same finder, same refusal to guess
// between two matches -- and the clickable-ancestor rule is what keeps the
// per-face COUNT labels under the columns out of it: they read "1" too, and
// nothing above them is clickable.
// A plain LABEL by its text, with no clickable ancestor required. The home's
// next-step hint is drawn by the game's own sampler rather than by LVGL -- the
// tiles are too -- so ctrl_for, which walks up for a clickable parent, cannot
// see it and reports it as a missing action.
// ---- THE INK CHECK: a control found by its text must actually be painted ----
//
// Every tap-by-text stop in this walk located its control in the LVGL TREE and
// tapped the middle of it. A control can be in that tree, carry the right
// label, take the tap and run its callback while painting nothing at all --
// and the walk cannot tell, because it never looked at the screen. That is not
// hypothetical: SAVE TO SD CARD shipped invisible on the encrypted backup
// screen, under a band fill created after it, and this walk tapped it happily
// and went green while the picture beside it showed no such button.
//
// So the frame gets asked. The control's own rectangle must carry INK: pixels
// that differ from the surface it sits on. A buried control's rectangle is the
// surface and nothing else.
//
// The test is deliberately the weakest one that catches burial. Not "is it the
// right colour", not "is the text legible" -- only "is anything drawn here at
// all". A control mid fade still has contrast; a control under an opaque fill
// has none. The mode is taken over the whole rectangle rather than assumed
// from a corner, because these controls sit on cards, bands and the page
// itself, and each is a different flat colour.
#define INK_ROW_MIN   3   // pixels off the surface colour before a row counts
#define INK_ROWS_MIN  4   // rows like that before the control counts as drawn
static bool obj_has_ink(lv_obj_t *o)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int x1 = a.x1 < 0 ? 0 : a.x1, y1 = a.y1 < 0 ? 0 : a.y1;
    int x2 = a.x2 >= HRES ? HRES - 1 : a.x2, y2 = a.y2 >= VRES ? VRES - 1 : a.y2;
    // Off screen, or too small to say anything about: not this check's call.
    if (x2 - x1 < 3 || y2 - y1 < 3) return true;

    // The surface colour, as the most common value in the rectangle. Flat
    // chrome means a handful of distinct values, so a small table holds them
    // and anything past it is already contrast.
    uint16_t val[16];
    int cnt[16], n = 0;
    for (int y = y1; y <= y2; y++)
        for (int x = x1; x <= x2; x++) {
            const uint16_t c = g_fb[y * HRES + x];
            int i = 0;
            for (; i < n; i++) if (val[i] == c) { cnt[i]++; break; }
            if (i == n && n < 16) { val[n] = c; cnt[n] = 1; n++; }
        }
    int mode = 0;
    for (int i = 1; i < n; i++) if (cnt[i] > cnt[mode]) mode = i;
    const uint16_t surface = val[mode];

    // ROWS, not a pixel total. A hairline crossing the rectangle, or the edge
    // of a neighbour, is one or two rows of difference and is not this control
    // being drawn; a word is fifteen or more.
    int rows = 0;
    for (int y = y1; y <= y2; y++) {
        int off = 0;
        for (int x = x1; x <= x2; x++)
            if (g_fb[y * HRES + x] != surface) off++;
        if (off >= INK_ROW_MIN && ++rows >= INK_ROWS_MIN) return true;
    }
    return false;
}

// A control that is ARRIVING is blank for a few frames and is not the fault
// this looks for: the card explainers, the firmware rows and the intro
// staggers all fade in, and the walk reaches some of them mid flight. So a
// blank rectangle is a question rather than a verdict -- let the frame settle
// and ask again. What never paints stays blank however long it is given, and
// that is the only thing that fails here.
//
// The frames are spent ONLY on a control that looked blank, so a walk with
// nothing buried in it runs exactly as it did before, on the same clock.
static bool obj_ink_settled(lv_obj_t *o)
{
    for (int i = 0; i < 10; i++) {
        if (obj_has_ink(o)) return true;
        pump(4);
        lv_refr_now(NULL);
    }
    return false;
}

// The second pass, and the note that says it was taken. A control whose word
// the kit cut short is still the control: tapping it is what an owner reading
// that locale would do, and missing it leaves the walk photographing the wrong
// screen for every stop after -- one lane in one translation deciding whether
// the rest of the walk is measured at all, which is the failure must_show's
// head fallback already exists to stop. The cut itself stays a CUT finding in
// the overlap gate.
static void find_act_cut(const char *txt)
{
    s_cut_ok = true;
    find_act(lv_screen_active(), txt);
    s_cut_ok = false;
    if (s_hit || s_bar_hits)
        printf("note: tap \"%s\": the action is drawn ELLIPSISED -- tapped by "
               "the head the kit drew, and the copy itself is a CUT finding\n",
               txt);
}

static lv_obj_t *ctrl_for(const char *txt, const char *how)
{
    s_hit = NULL; s_hits = 0; s_bar_hit = NULL; s_bar_hits = 0;
    s_wired_only = true;
    find_act(lv_screen_active(), txt);
    if (!s_hit && !s_bar_hits) find_act_cut(txt);
    if (s_bar_hits >= 1) {
        if (s_bar_hits > 1)
            printf("note: %d actions say \"%s\"; taking the topmost\n", s_bar_hits, txt);
        s_hit = s_bar_hit; s_hits = 1;
    }
    if (!s_hit || s_hits != 1) {
        printf("FAIL: %s \"%s\": %s\n", how, txt,
               !s_hit ? "no visible action says that" : "more than one does");
        g_walk_fails++;
        return NULL;
    }
    // Found in the tree. Now prove it is on the GLASS -- see obj_has_ink.
    lv_refr_now(NULL);
    if (!obj_ink_settled(s_hit)) {
        lv_area_t a; lv_obj_get_coords(s_hit, &a);
        printf("FAIL: %s \"%s\": in the tree at (%d,%d)-(%d,%d) and painting "
               "nothing -- it is under something, or drawn in its own "
               "background\n", how, txt, a.x1, a.y1, a.x2, a.y2);
        g_walk_fails++;
        return NULL;
    }
    return s_hit;
}

// Key-named actions keep the looser rule they have always had: their labels are
// words, the ambiguity check already covers them, and narrowing it now would be
// a change to two hundred existing taps for no fault anyone has seen.
static lv_obj_t *act_for(int key, const char *how)
{
    const char *txt = tr(key);
    s_hit = NULL; s_hits = 0; s_bar_hit = NULL; s_bar_hits = 0;
    s_wired_only = false;
    find_act(lv_screen_active(), txt);
    if (!s_hit && !s_bar_hits) find_act_cut(txt);
    if (s_bar_hits >= 1) {
        if (s_bar_hits > 1)
            printf("note: %d actions say \"%s\"; taking the topmost\n", s_bar_hits, txt);
        s_hit = s_bar_hit; s_hits = 1;
    }
    if (!s_hit || s_hits != 1) {
        printf("FAIL: %s \"%s\": %s\n", how, txt,
               !s_hit ? "no visible action says that" : "more than one does");
        g_walk_fails++;
        return NULL;
    }
    // Found in the tree. Now prove it is on the GLASS -- see obj_has_ink.
    lv_refr_now(NULL);
    if (!obj_ink_settled(s_hit)) {
        lv_area_t a; lv_obj_get_coords(s_hit, &a);
        printf("FAIL: %s \"%s\": in the tree at (%d,%d)-(%d,%d) and painting "
               "nothing -- it is under something, or drawn in its own "
               "background\n", how, txt, a.x1, a.y1, a.x2, a.y2);
        g_walk_fails++;
        return NULL;
    }
    return s_hit;
}

// The nth "?" chip right of x>700, top to bottom. The DETAILS page's four term
// chips sit in ONE column (x = RX+RW-26 = 714), and their y used to be hard
// coded into the walk -- then each of the three flag rows lost its explainer
// note and the column shrank, and a tap at the old y hit nothing. A walk that
// taps nothing above an empty frame is exactly the silent derail the first
// counter exists for, so the chips are found by their own marks and order
// instead: they are the only "?" labels in the page's right hand column.
static void det_chip_scan(lv_obj_t *o, lv_obj_t **found, int *n)
{
    if (*n >= 8) return;
    if (lv_obj_check_type(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        // ABSOLUTE coords, and a RECURSIVE walk. Both halves were wrong before:
        // lv_obj_get_x is relative to the parent, and this label's parent is the
        // 30px chip it is centred in, so its own x is about 10 in every column;
        // and the scan went screen -> child -> grandchild, while wt_screen puts
        // a container of its own between the active screen and anything a page
        // builds, which leaves these labels three deep. It found nothing on any
        // screen, in any locale, for either reason on its own.
        lv_area_t la; lv_obj_get_coords(o, &la);
        // y > 104: below the tab strip, so the deck's corner [ ? ] mark --
        // itself a "?" label past x=700 -- never counts as a term chip.
        if (t && strcmp(t, "?") == 0 && la.x1 >= SX(700) && la.y1 > SY(104))
            found[(*n)++] = o;
        return;
    }
    uint32_t c = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < c && *n < 8; i++)
        det_chip_scan(lv_obj_get_child(o, i), found, n);
}

static lv_obj_t *det_chip(int idx)
{
    lv_obj_t *found[8];
    int n = 0;
    det_chip_scan(lv_screen_active(), found, &n);
    // Top to bottom on the glass, for the same reason: every one of these
    // labels sits at the same y inside its own chip.
    for (int a = 0; a < n; a++)
        for (int b = a + 1; b < n; b++) {
            lv_area_t aa, ab;
            lv_obj_get_coords(found[a], &aa);
            lv_obj_get_coords(found[b], &ab);
            if (ab.y1 < aa.y1) {
                lv_obj_t *t = found[a]; found[a] = found[b]; found[b] = t;
            }
        }
    if (idx < 0 || idx >= n) {
        printf("FAIL: expected a %dth '?' chip in the details column, found %d\n",
               idx, n);
        g_walk_fails++;
        return NULL;
    }
    return found[idx];
}

// Press the action saying tr(key), hold for `hold` frames, release, settle for
// `settle`. hold = 3 is an ordinary tap; a hold-to-confirm wants its duration.
// A label whose text starts with `pre`, and the clickable row it sits in. The
// file list is a scrollable column of rows labelled with the filename itself,
// so nothing in STR_* names them and tap_str cannot reach one. Found by prefix
// rather than by y, because which row a file lands on depends on how many
// signatures are already on the card -- a number the walk changes as it goes.
static lv_obj_t *find_label_prefix(lv_obj_t *o, const char *pre) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
  if (lv_obj_check_type(o, &lv_label_class)) {
    const char *t = lv_label_get_text(o);
    return (t && strncmp(t, pre, strlen(pre)) == 0) ? o : NULL;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *r = find_label_prefix(lv_obj_get_child(o, i), pre);
    if (r) return r;
  }
  return NULL;
}

// The row, not the label: the label is a child of the pressable object and a
// press on it does not reach the row's own event.
static lv_obj_t *find_row_prefix(lv_obj_t *o, const char *pre) {
  lv_obj_t *l = find_label_prefix(o, pre);
  for (lv_obj_t *up = l ? lv_obj_get_parent(l) : NULL; up;
       up = lv_obj_get_parent(up))
    if (lv_obj_has_flag(up, LV_OBJ_FLAG_CLICKABLE)) return up;
  return NULL;
}

static int tap_row_prefix(const char *pre) {
  lv_obj_t *row = find_row_prefix(lv_screen_active(), pre);
  if (!row) {
    printf("FAIL: no file row starting \"%s\"\n", pre);
    g_walk_fails++;
    return 0;
  }
  lv_obj_scroll_to_view(row, LV_ANIM_OFF);
  pump(4);
  lv_area_t a;
  lv_obj_get_coords(row, &a);
  touch_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
  pump(3);
  release();
  pump(8);
  return 1;
}

// Tap a label by its exact text. For a figure whose x is computed at build
// time -- the input total sits past a caption of translated width and the "?"
// after it -- pressing where it actually landed is the only tap that proves
// anything, and a fixed coordinate would only ever prove the English screen.
// A CLICKABLE SPANGROUP, which every text helper above is blind to.
//
// find_label_prefix and must_show walk for lv_label_class, and a folded address
// is an lv_spangroup: three styled runs in one object with no label anywhere in
// it. So the receipt's destination line was invisible to the whole toolbox, the
// walk could not tap what it could not find, and the control shipped with every
// gate green and no test having touched it. It then failed on the bench, on a
// target a simulated tap hits dead centre and a finger does not.
//
// Clickable is the filter because screens carry decorative spangroups too, and
// only the control answers a press.
static lv_obj_t *find_span_click(lv_obj_t *o) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
  if (lv_obj_check_type(o, &lv_spangroup_class) &&
      lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE))
    return o;
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *r = find_span_click(lv_obj_get_child(o, i));
    if (r) return r;
  }
  return NULL;
}

static lv_obj_t *find_label_obj_exact(lv_obj_t *o, const char *needle) {
  if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
  if (lv_obj_check_type(o, &lv_label_class)) {
    const char *t = lv_label_get_text(o);
    return (t && strcmp(t, needle) == 0) ? o : NULL;
  }
  for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *r = find_label_obj_exact(lv_obj_get_child(o, i), needle);
    if (r) return r;
  }
  return NULL;
}

static void tap_label_exact(const char *txt)
{
    lv_obj_t *l = find_label_obj_exact(lv_screen_active(), txt);
    if (!l) {
        printf("FAIL: no label reading \"%s\" to tap\n", txt);
        g_walk_fails++;
        return;
    }
    lv_area_t a; lv_obj_get_coords(l, &a);
    touch_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
    pump(3);
    release();
    pump(10);
}

#if KISS_NARROW
// The LAST label on the screen whose text contains `needle`, in paint order,
// which is the one on top. A figure the screen states twice -- the hero and the
// strand under it both read 0.00060000 -- is told apart by which was built
// second, and a fixed coordinate cannot tell them apart on a canvas where the
// strand's column moves with the locale.
static void find_label_last(lv_obj_t *o, const char *needle, lv_obj_t **out)
{
    if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_check_type(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        if (t && strstr(t, needle)) *out = o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
        find_label_last(lv_obj_get_child(o, i), needle, out);
}

static void tap_label_last(const char *needle, int settle)
{
    lv_obj_t *l = NULL;
    find_label_last(lv_screen_active(), needle, &l);
    if (!l) {
        printf("FAIL: no label containing \"%s\" to tap\n", needle);
        g_walk_fails++;
        return;
    }
    lv_area_t a; lv_obj_get_coords(l, &a);
    touch_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
    pump(3);
    release();
    pump(settle);
}
#endif

// Tap a control by the text on it. Everything a walk taps this way survives a
// layout change; everything it taps by pixel does not, and does not say so --
// moving the dice card onto the 704 page lane silently moved four taps at once,
// and the house account of the coverage checker is that the usual outcome is
// worse than a loud failure: a tap that misses leaves every later save()
// photographing whatever is on screen instead, and the sweep comes back clean
// having checked the wrong thing.
static void tap_obj(lv_obj_t *p, int hold, int settle)
{
    if (!p) return;
    lv_area_t a; lv_obj_get_coords(p, &a);
    touch_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
    pump(hold);
    release();
    pump(settle);
}

static void tap_lbl(const char *txt, int hold, int settle)
{
    tap_obj(ctrl_for(txt, "tap"), hold, settle);
}

static void tap_str(int key, int hold, int settle)
{
    tap_obj(act_for(key, "tap"), hold, settle);
}

// SEARCH BY FINGERPRINT's keys, one character at a time, by the character on the key.
static void fpfind_type(const char *code)
{
    for (const char *p = code; *p; p++) {
        const char t[2] = { *p, 0 };
        tap_lbl(t, 3, 3);
    }
}

// Either SD dead end, opened and cancelled. The tap goes to the CARD and not
// to the words on it: the card is the control, and its OPEN CAMERA is drawn
// with its clickable flag removed so a child and a parent cannot both answer
// one press. find_row_prefix climbs from the heading to the nearest clickable
// ancestor, which is the card, exactly as it does for a file row.
//
// head_key is the dead end's own heading, and it is asserted twice: once to
// find the card, and once after CANCEL, because landing back on it is the
// whole of the return contract. SIGN reopens on the tab it remembers and the
// SD tab mounts on its way in, so nothing about the origin is stored -- and
// this is the stop that would notice if that stopped being true.
static void dead_end_camera(const char *what, int head_key)
{
    lv_obj_t *card = find_row_prefix(lv_screen_active(), tr(head_key));
    if (!card) {
        printf("FAIL: %s: no card to tap\n", what);
        g_walk_fails++;
        return;
    }
    tap_obj(card, 3, 30);
    must_show(what, tr(STR_N_NOTHING_SIGNED));   // the viewfinder's own line
    tap_str(STR_C_CANCEL, 3, 30);
    must_show(what, tr(head_key));
}

// The nth action carrying this label, top to bottom. A page of caution rows
// gives every row the same I UNDERSTAND, so act_for is right to refuse it --
// but the walk still has to press ROW ZERO, and a hard coded x cannot do it
// either: the action's left edge comes off the rendered width of its own
// word, which is a different number in every locale. This asks for the word
// and then for which one.
static lv_obj_t *s_nth[16];
static int s_nth_n;
static void find_nth(lv_obj_t *o, const char *txt)
{
    if (!o || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_check_type(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        size_t lt = t ? strlen(t) : 0, ln = strlen(txt);
        const bool hit = t && lt >= ln && strcmp(t + (lt - ln), txt) == 0 &&
                         (lt == ln || (lt >= ln + 2 &&
                                       t[lt - ln - 1] == ' ' && t[lt - ln - 2] == ' '));
        if (hit)
            for (lv_obj_t *p = o; p; p = lv_obj_get_parent(p))
                if (lv_obj_has_flag(p, LV_OBJ_FLAG_CLICKABLE)) {
                    bool seen = false;
                    for (int i = 0; i < s_nth_n; i++) if (s_nth[i] == p) seen = true;
                    if (!seen && s_nth_n < (int)(sizeof s_nth / sizeof *s_nth))
                        s_nth[s_nth_n++] = p;
                    break;
                }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
        find_nth(lv_obj_get_child(o, i), txt);
}
// Tap a control by a LITERAL substring of its label. tap_str and tap_str_nth
// both take a translation key, and a filename is not one -- it is the only
// thing on a file row that identifies it, and the row's position moves with
// every file the walk signs or deletes. Returns false when nothing on the
// screen carries the text, so a caller can page and ask again.
static lv_obj_t *s_lit;
static void find_lit(lv_obj_t *o, const char *txt)
{
    if (!o || s_lit || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    bool hit = false;
    if (lv_obj_check_type(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        hit = t && strstr(t, txt) != NULL;
    } else if (lv_obj_check_type(o, &lv_spangroup_class)) {
        // Every lit address on this device is a SPANGROUP, not a label -- a
        // grey head and an accented tail are two spans of one line. Asking only
        // labels found nothing and the walk tapped empty glass.
        char j[256]; size_t o2 = 0; j[0] = 0;
        uint32_t sn = lv_spangroup_get_span_count(o);
        for (uint32_t i = 0; i < sn && o2 + 1 < sizeof j; i++) {
            lv_span_t *sp = lv_spangroup_get_child(o, (int32_t)i);
            const char *t = sp ? lv_span_get_text(sp) : NULL;
            if (!t) continue;
            size_t n = strlen(t);
            if (o2 + n >= sizeof j) n = sizeof j - 1 - o2;
            memcpy(j + o2, t, n); o2 += n; j[o2] = 0;
        }
        hit = strstr(j, txt) != NULL;
    }
    // The climb stops short of the SCREEN. Every sign screen carries a swipe
    // watcher, which makes the screen itself clickable -- so a label with no
    // control of its own walked all the way up and handed the tap to the
    // gesture handler, which read it as a swipe past the last tab and opened
    // the glossary over a screen that was already gone. Four levels is deeper
    // than any row on this device and shallower than the screen.
    if (hit) {
        lv_obj_t *scr = lv_screen_active();
        lv_obj_t *q = o;
        for (int up = 0; q && up < 5; q = lv_obj_get_parent(q), up++) {
            if (q == scr) break;
            if (lv_obj_has_flag(q, LV_OBJ_FLAG_CLICKABLE)) { s_lit = q; return; }
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o) && !s_lit; i++)
        find_lit(lv_obj_get_child(o, i), txt);
}
static bool tap_lit(const char *txt, int hold, int settle)
{
    s_lit = NULL;
    find_lit(lv_screen_active(), txt);
    if (!s_lit) return false;
    tap_obj(s_lit, hold, settle);
    return true;
}

static void tap_str_nth(int key, int nth, int hold, int settle)
{
    const char *txt = tr(key);
    s_nth_n = 0;
    find_nth(lv_screen_active(), txt);
    // Top to bottom, because that is the order the owner reads them in.
    for (int i = 1; i < s_nth_n; i++) {
        lv_obj_t *v = s_nth[i]; lv_area_t a; lv_obj_get_coords(v, &a);
        int j = i - 1;
        for (; j >= 0; j--) {
            lv_area_t b; lv_obj_get_coords(s_nth[j], &b);
            if (b.y1 <= a.y1) break;
            s_nth[j + 1] = s_nth[j];
        }
        s_nth[j + 1] = v;
    }
    if (nth >= s_nth_n) {
        printf("FAIL: tap #%d \"%s\": only %d action(s) say that\n",
               nth, txt, s_nth_n);
        g_walk_fails++;
        return;
    }
    tap_obj(s_nth[nth], hold, settle);
}



// The two-part form, for a hold the walk photographs partway through.
// The slide-to-confirm bars fire by TRAVEL, not time: grip one by its words
// (the press lands mid-label; the bar measures from wherever the press
// starts) and drag right in indev-cadence steps. slide_go keeps the finger
// down so a stop can photograph a partial fill and keep dragging;
// slide_fire drags far enough to complete any bar on the device (the widest
// track is 330) and lets go.
static int s_slide_x, s_slide_y;
static void slide_grip(int key)
{
    lv_obj_t *p = act_for(key, "slide");
    if (!p) return;
    lv_area_t a; lv_obj_get_coords(p, &a);
    s_slide_x = (a.x1 + a.x2) / 2;
    s_slide_y = (a.y1 + a.y2) / 2;
    touch_at(s_slide_x, s_slide_y); pump(3);
}
static void slide_go(int px)          // absolute travel from the grip point, wide px
{
    for (int i = 1; i <= 6; i++) { touch_at(s_slide_x + SX(px) * i / 6, s_slide_y); pump(3); }
}
static void slide_at(int x, int y, int px)   // grip by a wide-canvas coordinate, drag, stay down
{
    s_slide_x = SX(x); s_slide_y = SY(y);
    touch_at(s_slide_x, s_slide_y); pump(3);
    slide_go(px);
}
// The same, gripped by a MEASURED point (a control's centre, on this
// board's canvas already); the travel is still a wide-canvas number.
static void slide_at_measured(int x, int y, int px)
{
    s_slide_x = x; s_slide_y = y;
    touch_at(s_slide_x, s_slide_y); pump(3);
    slide_go(px);
}
static void slide_fire(int key)
{
    slide_grip(key);
    slide_go(340);
    release(); pump(8);
}
// The return leg of a DOUBLE TRAVEL slide. The first leg only arrives -- the
// knob parks at the far end and the word becomes ONCE MORE -- so the gesture
// is no longer findable by its own label and the grip is by coordinate.
//
// It starts at the RIGHT end of the control and not at its centre, for the
// reason a real thumb would: leftward travel from the centre of a 310px bar
// runs out of panel at 208px, which is 78% of the 266 this needs, and a leg
// that cannot reach its own end simply opens the pause window instead.
static void slide_back(int x, int y, int px)
{
    touch(x, y); pump(3);
    for (int i = 1; i <= 6; i++) { touch_at(SX(x) - SX(px) * i / 6, SY(y)); pump(3); }
}

// The unlock word as used throughout the scripted walk. Kept as a helper for
// storage hot-plug coverage added at the end, so that test does not invent a
// second approximation of the gesture recognizer's real input.
// The word ALONE, no settling wait. Split out of draw_cover so a modifier stroke
// can still arrive: main.c holds a bare word for COVER_OPEN_DELAY_MS precisely
// so the stroke after it is classified against the same draw, and draw_cover's
// trailing pump(40) is 140ms past that window.
// ---- free marks, drawn as a hand would ------------------------------------
// Sampled coarser than 10px so the touch layer's decimation keeps them, and
// sized past WDF_MIN_SPAN. Positions are arbitrary on purpose: a free mark has
// no word to sit on, so anywhere on the panel has to work.
static void mark_line(void)  { for (int i = 0; i <= 10; i++) { touch(200 + i * 20, 400); pump(1); } release(); pump(2); }
static void mark_slash(void) { for (int i = 0; i <= 10; i++) { touch(180 + i * 18, 120 + i * 18); pump(1); } release(); pump(2); }
// Kept beside the two marks the walk draws: the free-mark vocabulary is the
// set a duress stroke can be drawn from, and a stop that needs a different
// shape should reach for one of these rather than invent a fourth. Unused
// today, and said so out loud now that these builds carry -Wall -Wextra.
__attribute__((unused)) static void mark_check(void) {
  for (int i = 0; i <= 4; i++) { touch(300 + i * 10, 200 + i * 20); pump(1); }
  for (int i = 1; i <= 6; i++) { touch(340 + i * 15, 280 - i * 25); pump(1); }
  release(); pump(2);
}
static void mark_circle(void) {
  static const int cx[] = {300,420,420,300,180,180,298};
  static const int cy[] = {140,200,300,360,300,200,143};
  for (unsigned i = 0; i < sizeof cx / sizeof cx[0]; i++) {
    // walk the edge so the ink is a loop, not seven far-apart samples
    int fx = i ? cx[i-1] : cx[0], fy = i ? cy[i-1] : cy[0];
    for (int t = 1; t <= 6; t++) { touch(fx + (cx[i]-fx)*t/6, fy + (cy[i]-fy)*t/6); pump(1); }
  }
  release(); pump(2);
}

// Three strokes inside the writing field (y 110..350), drawn the same way
// twice so gw_matches accepts them. Deliberately not KISS: the whole point of
// the screen is that the letters are the owner's own.
static void draw_own_letters(void)
{
  // Three strokes, and every number here is measured rather than guessed.
  // pump(3) per point: the indev reads about every 30ms, so the pump(1) that
  // draw_cover_word gets away with lands roughly a third of its samples.
  // pump(8) after each release: at pump(4) the lift was seen but the NEXT
  // press, starting where the last one ended, was folded into it -- strokes 2
  // and 3 delivered nothing to the canvas and fell through to the home screen
  // behind, which opened Sign and then SCAN under a write screen that still
  // looked right. Each stroke also starts somewhere new for the same reason.
  // None of this says anything about the device; it is how fast this harness
  // can inject a press, the same finding the 44-character login loop records.
  for (int i = 0; i <= 10; i++) { touch(240, 150 + i * 15); pump(3); }
  release(); pump(8);
  for (int i = 0; i <= 10; i++) { touch(300 + i * 22, 320); pump(3); }
  release(); pump(8);
  for (int i = 0; i <= 10; i++) { touch(560, 150 + i * 15); pump(3); }
  release(); pump(8);
}

// Twelve strokes, GW_MAX_STROKES, and thirteen: one past it, which the word
// screen refuses. Same coordinates work on the enrolment canvas (y 110..350)
// and on the game screen, which is the whole point -- the owner draws the same
// thing in both places. Everything stays inside y 110..350: a stroke outside
// the enrolment canvas is simply not captured there.
static void draw_twelve_strokes(void)
{
  for (int s = 0; s < 12; s++) {
    for (int i = 0; i <= 3; i++) { touch(120 + s * 40, 150 + i * 43); pump(3); }
    release(); pump(8);
  }
}

static void draw_thirteen_strokes(void)
{
  draw_twelve_strokes();
  for (int i = 0; i <= 11; i++) { touch(120 + i * 40, 330); pump(3); }
  release(); pump(8);
}

static void draw_cover_word(void)
{
  for (int i = 0; i <= 9; i++) { touch(140, 120 + i * 20); pump(1); }
  release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 - i * 13); pump(1); }
  release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 + i * 15); pump(1); }
  release(); pump(2);
  for (int i = 0; i <= 8; i++) { touch(285, 130 + i * 21); pump(1); }
  release(); pump(2);
  touch(420, 140); pump(1); touch(360, 152); pump(1);
  touch(345, 188); pump(1); touch(400, 212); pump(1);
  touch(422, 250); pump(1); touch(362, 286); pump(1);
  touch(342, 272); pump(1); release(); pump(2);
  touch(540, 140); pump(1); touch(480, 152); pump(1);
  touch(465, 188); pump(1); touch(520, 212); pump(1);
  touch(542, 250); pump(1); touch(482, 286); pump(1);
  touch(462, 272); pump(1); release();
}

static void draw_cover(void)
{
  draw_cover_word();
  // 40 frames, not 4. Whichever door this call ends up taking, main.c may hold
  // it for COVER_OPEN_DELAY_MS so the real wallet and the decoy cannot be told
  // apart by how fast the screen arrives. At 16ms a frame this is 640ms of
  // slack over a 500ms wait. Callers that land on the setup wizard or the
  // amnesic loader open immediately and do not need it; the slack costs them
  // nothing and stops this helper breaking if a caller changes door.
  pump(40);
}

// The owner's word in every walk route to the passphrase keyboard: the three
// strokes draw_own_letters writes on the word screen, drawn on the cover by
// the same function. Stored here from the same coordinates the touches use, so
// a route does not depend on which walk enrolled it; the enrolment screens
// have walks of their own that write it through the real canvas.
static void owner_word_store(void)
{
  int xs[40], ys[40], n = 0;
  uint8_t sid[40];
  for (int i = 0; i <= 10; i++) { xs[n] = SX(240); ys[n] = SY(150 + i * 15); sid[n++] = 1; }
  for (int i = 0; i <= 10; i++) { xs[n] = SX(300 + i * 22); ys[n] = SY(320); sid[n++] = 2; }
  for (int i = 0; i <= 10; i++) { xs[n] = SX(560); ys[n] = SY(150 + i * 15); sid[n++] = 3; }
  gw_template_t t;
  if (gw_make(xs, ys, sid, n, &t) != 0 || gw_stored_set(&t) != 0) {
    printf("FAIL: walk: could not store the owner's word\n");
    g_walk_fails++;
  }
}

// The K and the I of KISS, as draw_cover_word draws them, and no more.
static void draw_k_then_word_shape(void)
{
  for (int i = 0; i <= 9; i++) { touch(140, 120 + i * 20); pump(1); }
  release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 - i * 13); pump(1); }
  release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 + i * 15); pump(1); }
  release(); pump(2);
  for (int i = 0; i <= 8; i++) { touch(285, 130 + i * 21); pump(1); }
  release(); pump(2);
}

// The two S's of KISS, as draw_cover_word draws them.
static void draw_kiss_last_two(void)
{
  touch(420, 140); pump(1); touch(360, 152); pump(1);
  touch(345, 188); pump(1); touch(400, 212); pump(1);
  touch(422, 250); pump(1); touch(362, 286); pump(1);
  touch(342, 272); pump(1); release(); pump(2);
  touch(540, 140); pump(1); touch(480, 152); pump(1);
  touch(465, 188); pump(1); touch(520, 212); pump(1);
  touch(542, 250); pump(1); touch(482, 286); pump(1);
  touch(462, 272); pump(1); release();
}

// K, I and the first S of KISS at draw_cover_word's coordinates, sampled
// the way draw_own_letters is (pump(3) a point, pump(8) a lift) so the cover
// holds every point, and the same ink as a stored word.
static const int KIS_PTS[][3] = {   // x, y, stroke
  {140,120,1},{140,140,1},{140,160,1},{140,180,1},{140,200,1},
  {140,220,1},{140,240,1},{140,260,1},{140,280,1},{140,300,1},
  {140,210,2},{155,197,2},{170,184,2},{185,171,2},{200,158,2},{215,145,2},{230,132,2},
  {140,210,3},{155,225,3},{170,240,3},{185,255,3},{200,270,3},{215,285,3},{230,300,3},
  {285,130,4},{285,151,4},{285,172,4},{285,193,4},{285,214,4},
  {285,235,4},{285,256,4},{285,277,4},{285,298,4},
  {420,140,5},{360,152,5},{345,188,5},{400,212,5},{422,250,5},{362,286,5},{342,272,5},
};
#define KIS_N ((int)(sizeof KIS_PTS / sizeof KIS_PTS[0]))

static void draw_kis(void)
{
  for (int i = 0; i < KIS_N; i++) {
    touch(KIS_PTS[i][0], KIS_PTS[i][1]); pump(3);
    if (i + 1 == KIS_N || KIS_PTS[i + 1][2] != KIS_PTS[i][2]) { release(); pump(8); }
  }
}

static int kis_word_store(void)
{
  int xs[KIS_N], ys[KIS_N];
  uint8_t sid[KIS_N];
  for (int i = 0; i < KIS_N; i++) {
    xs[i] = SX(KIS_PTS[i][0]); ys[i] = SY(KIS_PTS[i][1]); sid[i] = (uint8_t)KIS_PTS[i][2];
  }
  gw_template_t t;
  return gw_make(xs, ys, sid, KIS_N, &t) == 0 && gw_stored_set(&t) == 0;
}

// The word step that ends every setup with a passphrase: write the owner's
// word twice and slide to save. There is no CANCEL in this run.
static void write_word_setup(const char *tag)
{
  pump(20);
  must_show(tag, tr(STR_WI_WORD_T));
  draw_own_letters();
  tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> once more
  draw_own_letters();
  tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> the stop screen
  slide_fire(STR_WI_HOLD);           // SLIDE TO SAVE
  must_show(tag, tr(STR_WI_DONE_T));
  tap_str(STR_C_OK, 3, 140);         // OK -> the signer opens
}

// The tap that finishes the owner's word on the cover: one touch that does
// not move, after the strokes. Nothing else needs it, and the word opens
// nothing without it.
static void finish_tap(void)
{
  touch(620, 240); pump(3); release(); pump(4);
}

// The cover waits for the hand to rest before it answers (COVER_OPEN_DELAY_MS):
// 90 frames is 1.4s, well past it.
static void draw_owner_word(void)
{
  owner_word_store();
  draw_own_letters();
  finish_tap();
  pump(83);    // 90 less the tap's 7, so later blinks keep their phase
}

// The two tap way in, drawn where a finger draws it: the same corner twice,
// well inside CW_QT_MS. Coordinates are the top left box kiss_coverword.h
// defines, which is also where the logo sits on the home screen.
static void quick_tap(void)
{
  touch(40, 40); pump(3); release(); pump(6);
}

// The same tap with nothing reading the seam between its press and its lift:
// what a repaint long enough to hide the lift looks like from the collector's
// side, which is the bug as it was reported from the glass. The touch cache
// counts the contact and hands it over one edge per pass afterwards
// (main/kiss_touch.h); before that existed the two taps arrived as one press.
static void tap_unseen(int x, int y)
{
  touch(x, y); release();
}

// The clock moving with nothing reading the seam at all: the firmware update
// writes its image on the LVGL task with the panel blacked, and a long modal
// does the same for shorter. Whatever was tapped during it stops being an input.
static void reader_asleep(int ms)
{
  lv_tick_inc((uint32_t)ms);
}

// kiss_lock() sets s_gest_swallow so the rest of the closing tap cannot
// become the first stroke of a word, and it clears on the next lift. Without a
// throwaway lift the K's spine is eaten and the word never completes. The
// corner is chosen because the menu's "tap to play" would start the game, and
// the gesture collector is skipped entirely while ST_PLAY.
static void lock_to_menu(void)
{
  extern void kiss_wiped_lock(void);   // = kiss_lock(); it wipes nothing
  kiss_wiped_lock();
  pump(30);
  touch(6, 470); pump(2); release(); pump(6);
}

// These prefixes uniquely select the first twelve SIM_WORDS from suggestion 0.
// They are the one shared fixture for a clean restore and the later rehearsal
// of the same words, so either path changing its autocomplete semantics breaks
// both at the real recovery keyboard rather than drifting into two fake seeds.
static const char *const SIM_12_PREFIXES[12] = {
  "g", "m", "no", "so", "sy", "fem",
  "fi", "at", "v", "fo", "c", "stay"
};

static void type_restore_prefix(const char *prefix)
{
  static const char *rows[] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
  static const int x0[] = { 44, 47, 53 };
  static const int dx[] = { 79, 88, 99 };
  static const int yy[] = { 254, 314, 374 };
  for (const char *p = prefix; *p; p++) {
    for (int r = 0; r < 3; r++) {
      const char *at = strchr(rows[r], *p);
      if (!at) continue;
      touch(x0[r] + (int)(at - rows[r]) * dx[r], yy[r]);
      pump(3); release(); pump(3);
      break;
    }
  }
}

// Type a short prefix on kiss_setup.c's recovery-word keyboard, then choose
// its first suggestion. Keeping this as a real touch walk means restore and
// the optional recovery rehearsal use the exact UI a person uses.
static void restore_word(const char *prefix)
{
  type_restore_prefix(prefix);
  // pump(8) after the release, not pump(3). The indev reads a press about
  // every 30ms, so at three frames the lift is seen but the NEXT press folds
  // into it -- and this helper is called eleven and twenty three times in a
  // row, so the error accumulates until a whole word goes missing and every
  // assertion after it is about a different screen. The same number, for the
  // same reason, as the nine-key passphrase loop below.
  touch(55, 182); pump(3); release(); pump(8);    // first suggestion (a bare word at 48,162 now)
}

// Press at one point, slide to another, stay there `rest` frames, lift. 12 is
// past KEY_SETTLE_MS with a poll to spare; 3 is one poll, a lifting finger's roll.
static void key_slide(int x, int y, int x2, int y2, int rest)
{
  touch(x, y); pump(6);
  touch(x2, y2); pump(rest);
  release(); pump(6);
}

// The wallet's passphrase, nine of one letter. pass_bits() wants 40 to get past
// the weak refusal and a lowercase pool is 4.7 bits a character, so nine is the
// shortest thing that opens the wizard at all. One repeated key keeps the tap
// coordinates exactly as simple as the single 'a' this replaces -- and every
// later login has to type the SAME thing, or it opens a different wallet under
// a different fingerprint and every assertion after it is about the wrong one.
// pump(6), not pump(3): the indev reads about every 30ms and these are nine
// presses of the SAME key, so at pump(3) the lift is seen but the next press
// folds into it and the count comes up short. The 44 character stress loop
// below already uses 6 for exactly this reason.
static void type_pass9(void)
{
  for (int i = 0; i < 9; i++) { touch(46, 278); pump(6); release(); pump(6); }
}

// ---- the walk owns its fixtures ----
// /tmp/simsd is platform_sd.c's SD_BASE on the host, and THREE binaries write
// into it: this walk, /tmp/kissoverlap (the same walk instrumented) and
// /tmp/kisstest (test_sdseed.c and test_fw.c both put files
// there). The sign screens list that directory and the walk taps rows by
// position, so one file left behind by any of them silently shifts which PSBT
// a tap opens -- and the failure surfaces as six missing labels on a verify
// screen, which reads exactly like a layout regression in whatever change is
// being tested. That cost a long false bisect on 2026-08-07.
//
// So the walk takes ownership instead of unlinking a list of names it happens
// to remember: everything goes, then the six fixtures are written back. Same
// for the host's wallet state files, which kisstest also writes -- a leftover
// provisioned seed starts the walk on a login screen instead of first boot.
//
// Nothing outside a run depends on what a previous run left.
//
// NOT a fix for run-to-run flakiness. The walk has been seen to give different
// results from a byte identical starting state under machine load; that is a
// separate defect and this function does not address it. What this buys is
// that the starting state is at least the same every time, so the next person
// bisecting has one fewer variable.
// Under KISS_SIM_TMP now, not only under a -DSIMSD: a compile-time override
// separates two BUILDS, and what was colliding is two RUNS of the same build,
// in one checkout, by different people. See kiss_simpath.h. Unset, this is
// still exactly "/tmp/simsd".
#ifndef SIMSD
KISS_SIM_PATH_FN(simsd_path, "simsd")
#define SIMSD simsd_path()
#endif

// Remove one file from the fake card by name. Every one of these used to be a
// literal "/tmp/simsd/x", which was the same string SIMSD expanded to and so
// looked equivalent -- until the card moved under KISS_SIM_TMP and the literals
// went on deleting a card nobody was using. The walk's REMOVE step then left
// four files standing, every row below them shifted, and three later stops
// photographed the wrong transaction while reporting a needle that was missing.
// Empty the simulated card of transactions. The two SIGN empty states are the
// only screens in the flow that need a card with nothing on it, and building
// that state by name would break the moment a fixture is added.
static void sd_clear_psbts(void) {
  DIR *d = opendir(SIMSD);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    const char *dot = strrchr(e->d_name, '.');
    if (dot && strcmp(dot, ".psbt") == 0) {
      char p[512];
      snprintf(p, sizeof p, "%s/%s", SIMSD, e->d_name);
      unlink(p);
    }
  }
  closedir(d);
}

static void sd_unlink(const char *name) {
  char p[256];
  snprintf(p, sizeof p, "%s/%s", SIMSD, name);
  unlink(p);
}

static FILE *sd_fopen(const char *name, const char *mode) {
  char p[256];
  snprintf(p, sizeof p, "%s/%s", SIMSD, name);
  return fopen(p, mode);
}

// Hoisted out of sim_fixture_reset so the walk can put the transactions
// BACK. The SIGN empty states need a card with nothing on it, and a step a
// hundred saves later still taps a file row -- deleting them and not
// restoring them opened the empty card under that tap instead.
static void sd_write_psbt_fixtures(void)
{
  // The six the sign walk taps, and the content each one's verify screen is
  // built from (sim_main.c's kiss_psbt_load stub branches on these words).
  // The names are chosen so a plain sort puts them in the order the walk taps:
  // payment-01, risky-STOP, silly-FEE, warn-COMBO, zsp-SPAY, zzz-UNPRV.
  static const struct { const char *name, *body; } FIXTURES[] = {
    { "payment-01.psbt", "fake-psbt-binary" },
    { "risky-STOP.psbt", "STOP"  },
    { "silly-FEE.psbt",  "FEE"   },
    { "warn-COMBO.psbt", "COMBO" },
    { "zsp-SPAY.psbt",   "SPAY"  },
    { "zzz-UNPRV.psbt",  "UNPRV" },
    // Sorts LAST on purpose: the walk taps rows by position, so a fixture
    // inserted anywhere else would shift every tap after it.
    //
    // The name is long because signed_name clamps the output to 63 bytes and
    // nothing on the SIGNED screen used to bound the label that shows it. This
    // one produces exactly 63 -- the worst case, reachable from a coordinator
    // that names its exports after the wallet and the date -- and it is the
    // only fixture that produces anything but a short one. The prefix and the
    // MANY body are unchanged, so it sorts where it always did and the walk's
    // position taps are untouched.
    { "zzzz-MANY-recipients-export-from-the-coordinator-app-01.psbt", "MANY" },
    // ... and this one sorts after THAT, for the same reason. Twenty coins into
    // one recipient with no change: the shape the elided middle exists for, and
    // the only fixture where n_total exceeds what ins[] can hold.
    { "zzzzz-MERGE.psbt", "MERGE" },
    // ...and this one after THAT, for the same reason: a file the loader
    // refuses outright, which is the only way to reach the "not a valid PSBT"
    // screen and the fix line under it.
    { "zzzzzz-GARBLE.psbt", "GARBLE" },
    // ...and this one last of all, same reason. A refusal with NO remedy:
    // stop_body answers four reasons and every other one of the thirty odd in
    // kiss_psbt.c falls through it, so this is the only fixture that reaches
    // the branch those thirty take. Without it the walk photographs the two
    // refusals that DO carry an instruction and nothing has ever rendered the
    // shape the rest of them wear.
    { "zzzzzzz-SIGHASH.psbt", "SHASH" },
  };
  for (unsigned i = 0; i < sizeof FIXTURES / sizeof FIXTURES[0]; i++) {
    char p[256];
    snprintf(p, sizeof p, "%s/%s", SIMSD, FIXTURES[i].name);
    FILE *f = fopen(p, "wb");
    if (f) { fputs(FIXTURES[i].body, f); fclose(f); }
  }
}

static void sim_fixture_reset(void) {
  mkdir(SIMSD, 0777);

  // Two passes: collect, close, then remove. Deleting inside the readdir loop
  // is the shape platform_sd.c avoids for the same reason -- see its comment
  // about f_readdir after f_unlink -- and there is no reason to write the
  // fragile version here just because the host happens to tolerate it.
  char doomed[64][256];
  int n = 0;
  DIR *d = opendir(SIMSD);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 64) {
      if (e->d_name[0] == '.') continue;
      snprintf(doomed[n++], sizeof doomed[0], "%s/%s", SIMSD, e->d_name);
    }
    closedir(d);
  }
  for (int i = 0; i < n; i++) remove(doomed[i]);

  sd_write_psbt_fixtures();

  // kiss_seed.c and kiss_seed_sd.c persist to these on the host build.
  static const char *const STATE[] = {
    "kiss_seed.txt",      "kiss_seed.txt.tmp",
    "kiss_seed_mode.txt", "kiss_seed_mode.txt.tmp",
    "kiss_seed_entq.txt", "kiss_device_key.bin",
  };
  for (unsigned i = 0; i < sizeof STATE / sizeof STATE[0]; i++) {
    char sp[192];
    remove(kiss_sim_path(sp, sizeof sp, STATE[i]));
  }
}

// ---- the corner shortcut, from a COLD BOOT --------------------------------
//
// THE ONE STATE THE WALK CANNOT BE IN. Reported from the glass: from a cold
// boot two taps in the top left corner of the game did nothing at all, and
// after one unlock by drawing the word they worked for the rest of the
// session. The walk already covers the pair, but only behind lock_to_menu(),
// which is a RE-lock: a session has been opened and closed, kiss_lock() has
// run, the LVGL indev exists, and every flag the collector reads has been
// through a cycle. Nothing had ever asked the corner a question on a device
// that had just been switched on.
//
// ITS OWN PROCESS, for the same reason the safe-mode harness in main() is one,
// and this one was measured rather than assumed. It was written as a walk stop
// first, at the only genuinely cold moment the walk has -- right after the
// first menu capture -- and the cost of two taps there was 133 of 599 frames
// moved on the 4.3in, 240 on the 3.5in, and tools/check_sim_taps.py red on the
// 3.5in with sim_login_shown equal to sim_login_caret. None of that is the
// stop's fault: the FIRST press of a run seeds the game's xorshift from its
// tick and its point (rng_seed in main/main.c), and the menu fruit, the accent
// motes, the fingerprint scramble and the caret blink are all phased off
// lv_tick. A tap at the cold moment moves both for the rest of the run, and a
// stop that reddens a gate is not a stop.
//
// WHAT THIS CANNOT PROVE, said plainly, because the line moved. The reported
// bug had two halves. The state half is the collector, the swallow flags and
// the pair detector, and it is checked below. The other half was the SEAM: on
// glass the controller is a one shot, it was polled on the repaint's clock, and
// the lift between the two taps was lost so they arrived as one press. The
// bookkeeping that keeps that lift is now compiled on this side too
// (main/kiss_touch.h) and MODE 2 below drives it, so what is left to the glass
// is the controller itself -- the 100 Hz sampler, the lift debounce, the GT911's
// ready-flag pre-check, and whether a finger really behaves the way the
// datasheet says. Those stay a hardware verdict on both boards.
//
// FIVE MODES, one process each, because a run can only be cold once. Each is
// the same corner shortcut asked a different way, and between them they hold
// down every rule the cache has:
//   1  a tap per pass, the way a panel that is keeping up delivers them. The
//      only mode that can check the FIRST tap on its own -- it has to arm the
//      pair without starting a round.
//   2  both taps inside ONE pass, which is the bug as it was reported. Nothing
//      reads the seam between the press and the lift, twice over. This is the
//      mode that fails if the collector is handed a level instead of edges;
//      mode 1 passes either way, which is why it is not enough on its own.
//   3  three taps inside one pass: a backlog deeper than it is allowed to be.
//      The newest two are kept, so the pair still answers and nothing absurd
//      comes out of the trim.
//   4  two taps inside one pass at DIFFERENT places, middle first. Each has to
//      arrive where it was made: the middle tap starts a round, and the corner
//      tap behind it is then ignored because the collector is skipped in ST_PLAY.
//      Replay both at the live point instead and they both land in the corner,
//      the pair fires and a signer opens on a device nobody asked one of -- so
//      this mode wants the round and NO signer.
//   5  mode 2's input with the reader asleep over it. A backlog older than the
//      cap is not an input any more and nothing at all may happen.
static int cold_corner(int mode)
{
  extern bool sim_game_playing(void);   // main/main.c, simulator only
  // What this mode's input is supposed to produce.
  const bool want_signer = (mode != 4 && mode != 5 && mode != 6);
  const bool want_round = (mode == 4);
  sim_boot_game();
  pump(130);                            // the settled menu a cold device shows
  if (sim_game_playing()) {
    printf("FAIL: a cold boot landed in Fruit Island\n");
    g_walk_fails++;
  }
  if (mode == 1) {
    // One tap in the corner ARMS the pair and must not start a round: a first
    // tap that launched Fruit Island would leave ST_MENU before the second
    // arrived, and the collector is skipped in ST_PLAY. quick_tap's 40,40 is
    // inside the CW_QT_BOX corner on both canvases.
    quick_tap();
    if (sim_game_playing()) {
      printf("FAIL: the first cold corner tap started Fruit Island\n");
      g_walk_fails++;
    }
    quick_tap();
    pump(KISS_NARROW ? 50 : 40);        // the hand-off, as the warm stop waits it out
  } else {
    if (mode == 4) {
      tap_unseen(400, 240);             // the middle: a plain "tap to play"
      tap_unseen(40, 40);
    } else {
      tap_unseen(40, 40); tap_unseen(40, 40);
      if (mode == 3) tap_unseen(40, 40);
    }
    // THE INDEV IS NOT REPLAYED TO, and this is where that is cheap to pin: a
    // backlog is standing right now, so a reader wired to the edges would
    // answer "pressed" here while the scripted finger is up. The whole fix for
    // a phantom press on a freshly opened signer is which of the two answers
    // kiss_ui.c is given, and nothing else in this tree asks.
    {
      int ux = 0, uy = 0;
      if (platform_read_touch_ui(&ux, &uy)) {
        printf("FAIL: the UI reader was handed a queued press at %d,%d\n", ux, uy);
        g_walk_fails++;
      }
    }
    // Long enough that the whole backlog has aged out, and well past CW_QT_MS
    // so the two taps could not pair even if they were delivered.
    if (mode == 5) reader_asleep(1000);
    // MODE 6 is mode 5 with the reader having read ONE pass first, so it is
    // already part way through the backlog when the stall begins. The age
    // question has to be asked again for the contacts that arrive after it,
    // or a tap a second old is replayed at full age -- and on this screen that
    // opens a signer.
    if (mode == 6) {
      pump(1);
      tap_unseen(40, 40); tap_unseen(40, 40);
      reader_asleep(1000);
    }
    // The hand-off, plus the passes the replay itself costs: one edge reaches
    // the collector per pass, so a pair is four before the door even opens.
    pump(KISS_NARROW ? 60 : 50);
  }
  if (sim_game_playing() != want_round) {
    printf("FAIL: Fruit Island %s running after the cold taps\n",
           want_round ? "is not" : "is");
    g_walk_fails++;
  }
  uint8_t fp[4];
  kiss_ui_last_fp(fp);
  bool opened = fp[0] || fp[1] || fp[2] || fp[3];
  if (opened != want_signer) {
    printf("FAIL: the cold corner taps %s a signer\n",
           want_signer ? "opened nothing instead of" : "opened");
    g_walk_fails++;
  }
  // The spare, not the passphrase route: the same property the warm stop pins.
  must_not_show("cold-corner/no-keyboard", tr(STR_L_TYPE_PROMPT));
  // And no finger left behind on whatever is on screen now. A replay handed a
  // press it never gets to take back holds the indev down on the screen the
  // door just drew, which is the shape of every phantom this layer can produce.
  int hx = 0, hy = 0;
  if (platform_read_touch_ui(&hx, &hy)) {
    printf("FAIL: a press was left on the glass at %d,%d\n", hx, hy);
    g_walk_fails++;
  }
  // No frame saved. This process shares the scratch with the walk, and a
  // picture written here would land among the walk's numbered frames for
  // tools/check_sim_taps.py to compare against its neighbours.
  printf("COLDCORNER\t%d\t%s\n", mode, g_walk_fails ? "FAIL" : "ok");
  printf("sim done\n");
  return g_walk_fails ? 1 : 0;
}

// SIM_SHARED: the review, slide, card exit and QR exit of a share only pass,
// then the review of the pass that signs. Opened straight onto the signer
// (sim_open_signer) with the card holding nothing but the two fixtures.
extern void sim_open_signer(const char *mnemonic, const char *passphrase);
static void shared_put(const char *name, const char *body)
{
  FILE *f = sd_fopen(name, "wb");
  if (f) { fputs(body, f); fclose(f); }
}
// Three outputs page, and the slide stays inert until the last one has been
// on the glass: turn the page the way the MANY stop does.
static void shared_read_to_end(void)
{
  // The slide ignores a press for SIGN_ARM_MS after the caution was accepted,
  // and with every recipient already on the first page the loop below never
  // pumps, so the grip landed inside that window and the slide never moved.
  pump(40);
  for (int f = 0; f < 8 && !kiss_sign_test_armed(); f++) {
    for (int i = 0; i <= 8; i++) { touch(600 - i * 14, 250); pump(3); }
    release(); pump(40);
  }
  if (!kiss_sign_test_armed()) {
    printf("FAIL: shared: the slide never armed\n");
    g_walk_fails++;
  }
}
static int shared_walk(void)
{
  sim_boot_game();
  pump(130);
  sim_open_signer("abandon abandon abandon abandon abandon abandon abandon "
                  "abandon abandon abandon abandon about", NULL);
  pump(60);
  sd_clear_psbts();
  shared_put("a-SHAREONLY.psbt", "SHAREONLY");
  shared_put("b-SHAREDSEND.psbt", "SHAREDSEND");

  // ---- share only, from the card ----
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab -> the list
  touch(328, 150); pump(3); release(); pump(8);     // row 0 -> share only review
  save("/tmp/sim_shared_only_verify.ppm");   // own process: SIM_SHARED
  must_show("shared/share only row", tr(STR_S_C_SHARE_ONLY));
  must_show("shared/share only slide", tr(STR_S_HOLD_TO_SHARE));
  touch(753, 123); pump(3); release(); pump(30);    // "?" -> WHY FLAGGED
  save("/tmp/sim_shared_only_why.ppm");   // own process: SIM_SHARED
  tap_str(STR_C_OK, 3, 6);
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 6);         // accept the row
  save("/tmp/sim_shared_only_ack.ppm");   // own process: SIM_SHARED
  shared_read_to_end();                             // the third output pages
  save("/tmp/sim_shared_only_end.ppm");   // own process: SIM_SHARED
  slide_grip(STR_S_HOLD_TO_SHARE); slide_go(141);
  save("/tmp/sim_shared_only_hold.ppm");   // own process: SIM_SHARED
  slide_go(320); release(); pump(64);
  save("/tmp/sim_shared_only_reveal.ppm");   // own process: SIM_SHARED
  pump(152);
  touch(400, 240); pump(3); release(); pump(20);    // end the arrival motion
  save("/tmp/sim_shared_only_done.ppm");   // own process: SIM_SHARED
  must_show("shared/done title", tr(STR_S_SHARE_T));
  must_show("shared/done next step", tr(STR_S_SD_NEXT_SHARE));
  tap_str(STR_C_DONE, 3, 6);                        // DONE -> home

  // ---- share only, by QR ----
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_SCAN_QR, 3, 30);
  tap_str(STR_S_OPEN_CAM, 3, 6);
  {
    uint8_t fake[300];
    memset(fake, 0x5A, sizeof fake);
    memcpy(fake, "psbt\xff", 5);
    memcpy(fake + 40, "SHAREONLY", 9);
    qrt_encoder_t *enc = qrt_encoder_new(QRT_FMT_UR, fake, sizeof fake);
    char part[600];
    for (int i = 0; i < 32 && kiss_scan_active(); i++) {
      if (enc && qrt_encoder_next(enc, part, sizeof part) == 0)
        kiss_scan_inject(part, strlen(part));
      pump(2);
    }
    qrt_encoder_free(enc);
  }
  pump(8);
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 6);
  shared_read_to_end();
  slide_grip(STR_S_HOLD_TO_SHARE); slide_go(320);
  pump(45); release(); pump(120);
  pump(100);
  touch(400, 240); pump(3); release(); pump(20);    // end the arrival motion
  save("/tmp/sim_shared_only_qr.ppm");   // own process: SIM_SHARED
  must_show("shared/qr title", tr(STR_S_SHARE_T));
  must_show("shared/qr next step", tr(STR_S_QR_SUB_SHARE));
  tap_str(STR_C_DONE, 3, 6);

  // ---- the pass that signs, from the card ----
  touch(130, 240); pump(3); release(); pump(6);
  tap_str(STR_S_FROM_SD, 3, 30);
  touch(328, 216); pump(3); release(); pump(8);     // row 1 -> complete review
  save("/tmp/sim_shared_send_verify.ppm");   // own process: SIM_SHARED
  must_show("shared/complete row", tr(STR_S_C_SHARED));
  must_show("shared/complete slide", tr(STR_S_HOLD_TO_SIGN));
  touch(753, 123); pump(3); release(); pump(30);
  save("/tmp/sim_shared_send_why.ppm");   // own process: SIM_SHARED
  tap_str(STR_C_OK, 3, 6);
  // Signed: only our input was, so the caption must not say ALL 2.
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 6);         // accept the row
  shared_read_to_end();
  slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);
  release(); pump(64);
  {
    char all[64];
    snprintf(all, sizeof all, tr(STR_S_ALL_SIGNED_FMT), 2u);
    if (find_label_text(lv_screen_active(), all)) {
      printf("FAIL: shared/done says all inputs signed: \"%s\"\n", all);
      g_walk_fails++;
    }
    if (!find_label_text(lv_screen_active(), tr(STR_S_SIGNED_T))) {
      printf("FAIL: shared/done does not say signed\n");
      g_walk_fails++;
    }
  }
  save("/tmp/sim_shared_send_signed.ppm");   // own process: SIM_SHARED
  // The screens this pass opens, for tools/check_screen_coverage.py, which
  // reads this process as well as the main walk: SHARE ADDED opens only here.
  if (getenv("SCREENCOVER_LIST")) {
    int b[STR_N];
    int m = wt_sim_built(b, (int)(sizeof b / sizeof b[0]));
    for (int i = 0; i < m; i++) printf("BUILT\t%s\n", wt_sim_title_key(b[i]));
  }
  printf("sim done\n");
  return g_walk_fails ? 1 : 0;
}

int main(void) {
  // Before anything touches the fake card. Two walks on one scratch invent
  // failures rather than colliding loudly; see kiss_simpath.h.
  kiss_sim_lock(WALK_NAME);
  // Under the lock, so this only ever clears frames this run is about to
  // replace. State and fixtures are left alone; see kiss_simpath.h.
  {
    int swept = kiss_sim_sweep_frames();
    if (swept) printf("swept %d frame(s) from the last run\n", swept);
    // When this run began. tools/check_sim_taps.py calls a frame older than
    // this file a leftover.
    char started[224];
    snprintf(started, sizeof started, "%s/sim_walk_started", kiss_sim_root());
    FILE *f = fopen(started, "w");
    if (!f) { perror(started); return 1; }
    fclose(f);
  }
  const char *sl = getenv("SIM_LANG");
  if (sl && *sl && strcmp(sl, "en") != 0) {
    for (int i = 0; i < I18N_LANG_N; i++)
      if (strcmp(i18n_lang_info(i)->code, sl) == 0) {
        i18n_set_lang(i);
        g_lang_code = sl;
      }
    if (!g_lang_code) { fprintf(stderr, "unknown SIM_LANG %s\n", sl); return 1; }
  }

  // seed the fake SD card for the step-5 Sign flow
  sim_fixture_reset();

  // SIM_DENOM=btc walks every amount in BTC instead of sats, so a run can
  // photograph each sign screen in the other unit.
  const char *sd = getenv("SIM_DENOM");
  if (sd && strcmp(sd, "btc") == 0) wt_denom_set(WT_DENOM_BTC);
  if (sd && strcmp(sd, "sats") == 0) wt_denom_set(WT_DENOM_SATS);

  // app_main does this right after the display comes up, and the Settings
  // footer reports it ("noise source"). Without it the walk would render an
  // amber OFF on a state that only means "the sim skipped boot".
  kiss_trng_start();

  lv_init();
#if KISS_LV_EXTRA_POOL
  kiss_lv_pool_extend();   // the board's second LVGL pool, as its board file adds it
#endif
  lv_display_t *d = lv_display_create(HRES, VRES);
  lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
  static uint8_t buf[HRES * 60 * 2];
  lv_display_set_buffers(d, buf, NULL, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_flush_cb(d, flush_cb);

#ifdef OVERLAPCHECK
  // Before the walk, because it needs a display and nothing else.
  if (getenv("OVERLAPCHECK_SELFTEST")) return oc_selftest();
#endif

  sim_pick_accent();

  // Focused boot-routing harness for tools/check_screen_coverage.py. Each
  // non-OK settings status runs in its own process, before any game object or
  // timer exists, and must stop on the literal safe-mode screen. This screen
  // cannot participate in wt_screen's translated-title registry, so a separate
  // machine-readable marker is the only honest way to include it in coverage.
  const char *safe_boot = getenv("SCREENCOVER_SAFEBOOT");
  if (safe_boot && *safe_boot) {
    char *end = NULL;
    long raw = strtol(safe_boot, &end, 10);
    if (!end || *end || raw < WSETTINGS_LOAD_NVS_NO_FREE_PAGES ||
        raw > WSETTINGS_LOAD_NVS_READ_FAILED) {
      fprintf(stderr, "bad SCREENCOVER_SAFEBOOT status: %s\n", safe_boot);
      return 1;
    }
    int err = 0x5A00 + (int)raw;
    kiss_settings_sim_set_load_result((kiss_settings_load_status_t)raw, err);
    sim_boot_game();
    pump(20);
    char cause[32];
    snprintf(cause, sizeof cause, "code 0x%X", err);
    must_show("safe-boot/title", "STORAGE LOCKED");
    must_show("safe-boot/cause", cause);
    must_not_show("safe-boot/no-game", "TAP TO PLAY");
    save("/tmp/sim_storage_locked.ppm");   // own process: not in walk order
    printf("SAFEBOOT\tSTORAGE LOCKED\t%s\n",
           kiss_settings_load_status_name((kiss_settings_load_status_t)raw));
    printf("sim done\n");
    return g_walk_fails ? 1 : 0;
  }

  // The corner shortcut on a device that has just been switched on, in the mode
  // the variable names -- 1, 2 or 3, and the long note above cold_corner() says
  // what each one drives, what it cost to run it here and what it still cannot
  // prove. Its own process. Run it BEFORE any walk whose frames are going to be
  // read: the sweep above has already run by the time it gets here.
  const char *cold = getenv("KISS_COLD_CORNER");
  if (cold && *cold) {
    char *end = NULL;
    long mode = strtol(cold, &end, 10);
    if (!end || *end || mode < 1 || mode > 6) {
      fprintf(stderr, "bad KISS_COLD_CORNER mode: %s\n", cold);
      return 1;
    }
    return cold_corner((int)mode);
  }

  // The two passes of a shared silent payment send, in a process of their
  // own so the canonical walk and every gate reading it are untouched.
  if (getenv("SIM_SHARED")) return shared_walk();

  sim_boot_game();
  pump(20);                                      // ~320ms: logo letters mid-drop
  save("/tmp/sim_menu_intro.ppm");
  pump(110);                                     // letters land, fruit hop in (~2.1s): settled
  save("/tmp/sim_menu.ppm");

  // idle -> attract-mode screensaver; let the fruit drift into view, then capture it
  pump(3760);                                    // ~60s with no touch triggers saver_show()
  pump(240);                                     // ~3.8s for the floating fruit to rise on screen
  save("/tmp/sim_saver.ppm");
  touch(400, 240); pump(2); release(); pump(6);  // a touch wakes the screensaver

  touch(400, 240); pump(2); release(); pump(4);  // tap to start (landscape 800x480)
  pump(14);                                      // a couple fruit airborne

  // swipe across the wide field, slicing to stay alive; measure redraw cost (the lag proxy)
  meas_reset();
  int sf = 0;
  for (int s = 0; s < 6; s++) {
    for (int i = 0; i < 12; i++) { touch(80 + i * 56, 110 + i * 28); pump(1); sf++; }
    release(); pump(1); sf++;
    if (s == 0) save("/tmp/sim_play.ppm");       // gameplay frame
  }
  meas_report("swipe", sf);
  save("/tmp/sim_swipe.ppm");

  // stop slicing -> fruit fall, lives lost -> game over; capture the landscape card
  for (int i = 0; i < 260 && /* until over */ 1; i++) pump(1);
  save("/tmp/sim_over.ppm");

  // baked game-over buttons: PLAY AGAIN restarts, MENU -> main menu
  touch(400, 410); pump(3); release(); pump(4);     // PLAY AGAIN -> fresh run
  save("/tmp/sim_playagain.ppm");                   // HUD back: score 0, hearts
  for (int i = 0; i < 700; i++) pump(1);            // fruit fall unsliced -> game over again
  touch(682, 57); pump(3); release(); pump(120);    // MENU -> menu (full re-intro settles)
  save("/tmp/sim_menu_back.ppm");

  // draw the word "KISS" -> the SPARE signer appears (K spine+arms, I, S, S)
  //
  // The bare word opens the spare and nothing else, on every device, configured
  // or not: that is kiss_duress_judge, and the routing block a hundred lines
  // below asserts it directly. This frame used to be saved as sim_login.ppm
  // with a comment claiming a passphrase keyboard. It has been a wallet home
  // ever since the routing fork was closed, so the fifteen taps that followed
  // were landing on home tiles and SIGN screens while still being saved under
  // sim_login_* names -- 46,278 is the left edge of the Sign card, which is why
  // "hold 'a'" photographed the SIGN screen. check_sim_taps only caught the two
  // pairs where the stray taps happened to change nothing.
  //
  // Recorded as well as captured: see save_seq(). A beat on the untouched menu
  // first, so the GIF opens on the thing everyone else sees. The GIF stays on
  // the bare word on purpose -- it is the demo, and the modifier stroke is not
  // a thing to teach in a loop anyone can watch.
  g_seq_on = 1; pump(8);
  draw_cover();                                      // = the word; helper waits out COVER_OPEN_DELAY_MS
  // The signer's own opening runs for another ninety ticks after the word is
  // recognised: the fingerprint scrambles in mid screen, then flies into its
  // pill and the four tile captions arrive. pump(5) stopped recording five
  // frames in, so the GIF's last frame -- the one it holds on -- was a home
  // page with 00000000 where the fingerprint goes and no captions under the
  // icons. Reported from the bench as a pause on a dumb looking screen, and
  // it was: the recording ended before the screen was finished. The tail is
  // generous on purpose; gen_docs_shots.py finds where the screen stops
  // moving and trims the rest.
  pump(80); g_seq_on = 0;
  save("/tmp/sim_spare_home.ppm");                  // the spare, opened by the word alone

  // The passphrase keyboard takes the word AND the modifier stroke. Nothing
  // else reaches it, so everything below has to come in that way.
  lock_to_menu();
  draw_owner_word();
  pump(10);
  save("/tmp/sim_login.ppm");                       // the passphrase keyboard

  // type "abc" on the QWERTY (kb y0=158, 4 rows ~76px: centers 202/278/354/430)
  touch(46, 278); pump(3); release(); pump(3);      // 'a' (row 2, col 0)
  save("/tmp/sim_login_a.ppm");                     // last char should be flashing
  touch(481, 354); pump(3); release(); pump(3);     // 'b' (row 3)
  touch(306, 354); pump(3); release(); pump(3);     // 'c' (row 3)
  pump(70);                                         // > FLASH_MS: all masked now
  save("/tmp/sim_login_typed.ppm");
  touch(696, 38); pump(3); release(); pump(3);      // SHOW toggle
  save("/tmp/sim_login_shown.ppm");

  // tap-to-edit, SHOW only. "abc" is centred in the 704px slot at font28, so
  // the three glyphs sit around x 374..425 with the entry row at y~109. Tap
  // the left half of 'b', insert, take it back out, then send the caret to the
  // end so the symbol-plane walk below still starts from exactly "abc".
  touch(395, 109); pump(3); release(); pump(3);     // caret lands before 'b'
  save("/tmp/sim_login_caret.ppm");                 // bar between 'a' and 'b'
  touch(127, 353); pump(3); release(); pump(3);     // 'z' inserted mid-string
  save("/tmp/sim_login_caret_ins.ppm");             // reads "azbc"
  touch(753, 353); pump(3); release(); pump(3);     // backspace takes the 'z' back
  save("/tmp/sim_login_caret_del.ppm");             // reads "abc" again
  touch(700, 109); pump(3); release(); pump(3);     // tap past the text: caret to the end

  // symbol planes: #1! -> type '.' -> #2~ -> type '~' -> abc (entry: "abc.~")
  touch(70, 430); pump(3); release(); pump(3);      // #1! (bottom-left key)
  save("/tmp/sim_login_sym1.ppm");
  touch(488, 353); pump(3); release(); pump(3);     // '.' (plane 1, row 3)
  touch(47, 353); pump(3); release(); pump(3);      // #2~ (plane 1, row 3 col 0)
  save("/tmp/sim_login_sym2.ppm");
  touch(576, 353); pump(3); release(); pump(3);     // '~' (plane 2, row 3)
  touch(70, 430); pump(3); release(); pump(3);      // abc -> letters again
  save("/tmp/sim_login_back.ppm");                  // space/OK ctrls must survive

  // long-press: char keys must NOT repeat, backspace MUST
  touch(46, 278); pump(50); release(); pump(3);     // hold 'a' ~800ms
  save("/tmp/sim_login_hold_a.ppm");                // counter must read 6 characters
  touch(753, 353); pump(80); release(); pump(3);    // hold backspace ~1.3s -> wipes all
  save("/tmp/sim_login_hold_bs.ppm");               // counter must read 0
  // 6, not 3. Repeated taps on the SAME key need a press long enough for the
  // indev to sample it as its own click: at pump(3) this loop entered 22 of its
  // 44 characters and at pump(4) it entered 30, so the frame below was labelled
  // "44 chars, 14pt" while photographing 22 at font23. Measured, not guessed --
  // 5 is where all 44 arrive and 6 keeps a frame of slack. Nothing here says
  // anything about the device: it is how fast this harness can inject a press,
  // and a real controller reports continuously while a finger is down.
  for (int i = 0; i < 44; i++) { touch(46, 278); pump(6); release(); pump(6); } // 44 chars
  pump(70);                                         // all masked
  save("/tmp/sim_login_long.ppm");                  // 14pt now, tail visible, no clip
  touch(753, 353); pump(640); release(); pump(3);   // hold backspace: wipe all 44
  touch(46, 278); pump(3); release(); pump(3);      // retype 'a' so OK unlocks non-empty
  touch(467, 430); pump(3); release(); pump(3);     // space -> counter flags it
  save("/tmp/sim_login_space.ppm");                 // "2 characters (1 space)"

  touch(725, 430); pump(3); release(); pump(25);    // OK; let the code card pop-in settle
  save("/tmp/sim_fp.ppm");                          // fingerprint reveal
  tap_str(STR_L_TAP_TO_OPEN, 3, 12);    // TAP TO OPEN -> hex noise decrypting
  save("/tmp/sim_fp_scramble.ppm");                 // mid-descramble, center of home screen
  // 20 on the 3.5in, whose hand-off runs at half length (WT_MOTION_MS): at 50
  // the chip had already faded in and there was nothing left in flight.
  pump(KISS_NARROW ? 20 : 50);                      // code locks; glide to the chip begins
  save("/tmp/sim_fp_fly.ppm");                      // mid-glide
  pump(70);                                         // landed; chip + caption faded in
  save("/tmp/sim_home.ppm");

  // The theme tag is a CONTROL on this page: framed like the fingerprint chip,
  // and a tap on it is the Settings swatch's own step. Once round all of them,
  // so everything after this stop is still dressed as it was; the frame saved
  // after the first tap is the one that shows the page repainted in place.
  {
    const int was = wt_accent_get();
    for (int i = 0; i < WT_ACC_N; i++) {
      touch(700, 437); pump(3); release(); pump(6);
      if (wt_accent_get() != (was + 1 + i) % WT_ACC_N) {
        printf("FAIL: home theme tag: tap %d did not step the theme\n", i + 1);
        g_walk_fails++;
      }
      if (i == 0) save("/tmp/sim_home_theme.ppm");
    }
    if (wt_accent_get() == was)
      printf("ok: the home theme tag steps the theme and comes round\n");
  }

  pump(90);                                         // ~1.4s idle: motes drift up
  save("/tmp/sim_home_idle.ppm");                   // motes at new positions here
  pump(120);                                        // more drift
  save("/tmp/sim_home_idle2.ppm");                  // motes should have moved further up


  // ---- unlock routing: KISS opens the decoy, the owner's word the keyboard ----
  //
  // kiss_duress_judge is unit tested in sim/test_duress.c and the readers in
  // sim/test_coverword.c, but that proves the rule in isolation. This drives
  // the whole path through the real touch layer, because unlock_kind lives in
  // main.c and no test binary links it.
  //
  // HERE, and not at the end of the walk, because kiss_lock() returns early
  // unless the home is up. This is the last point where the home is genuinely
  // open. The block restores the session it borrows, so every frame after it
  // is unaffected.
  {
    extern int g_last_unlock_kind;
    // Finish the login a REAL route left up, so every case starts from the
    // open home: lock_to_menu is a no-op while the keyboard is up.
    #define WALK_FINISH_LOGIN() do { type_pass9(); \
        touch(725, 430); pump(3); release(); pump(25); \
        tap_str(STR_L_TAP_TO_OPEN, 3, 12); pump(120); } while (0)
    #define WALK_ROUTE(tag, want) do { \
        if (g_last_unlock_kind != (want)) { \
          printf("FAIL: %s: routed %d, expected %d\n", (tag), \
                 g_last_unlock_kind, (want)); \
          g_walk_fails++; } } while (0)

    owner_word_store();

    lock_to_menu();
    g_last_unlock_kind = -2;
    draw_cover();
    WALK_ROUTE("routing/kiss", WDR_DECOY);
    must_not_show("routing/kiss", tr(STR_L_TYPE_PROMPT));

    lock_to_menu();
    g_last_unlock_kind = -2;
    draw_owner_word();
    WALK_ROUTE("routing/word", WDR_REAL);
    must_show("routing/word", tr(STR_L_TYPE_PROMPT));
    WALK_FINISH_LOGIN();

    // The word with no tap after it opens nothing: a pause is never the end
    // of a word, so KISS paused partway can never reach the keyboard.
    {
      const unsigned long f0 = g_pumped;
      lock_to_menu();
      g_last_unlock_kind = -2;
      owner_word_store();
      draw_own_letters();
      pump(90);
      WALK_ROUTE("routing/word-without-tap", -2);
      must_not_show("routing/word-without-tap", tr(STR_L_TYPE_PROMPT));
      pump(200);                        // the collector's 3s idle clear
      pump_phase(f0);
    }

    // A slip first, then the word: the word is the WHOLE drawing, so the slip
    // spoils it and nothing opens. After the 3 s rest that clears the drawing
    // the word alone opens the keyboard.
    lock_to_menu();
    mark_circle();
    pump(40);
    g_last_unlock_kind = -2;
    draw_owner_word();
    WALK_ROUTE("routing/slip-then-word", -2);
    must_not_show("routing/slip-then-word", tr(STR_L_TYPE_PROMPT));
    {
      const unsigned long f0 = g_pumped;
      pump(200);                        // the collector's 3s idle clear
      draw_owner_word();
      pump_phase(f0);
    }
    WALK_ROUTE("routing/slip, rest, word", WDR_REAL);
    WALK_FINISH_LOGIN();

    // ...and the same for KISS.
    lock_to_menu();
    mark_line(); mark_slash();
    pump(40);
    g_last_unlock_kind = -2;
    draw_cover();
    WALK_ROUTE("routing/slip-then-kiss", WDR_DECOY);

    // KISS drawn slowly, with a long pause after its I: nothing opens in the
    // pause (no tap has said a word is done), and the two S's that finish it
    // open the decoy, as on the case above, so the walk goes on from the
    // same screen it always has.
    {
      const unsigned long f0 = g_pumped;
      lock_to_menu();
      g_last_unlock_kind = -2;
      owner_word_store();
      draw_k_then_word_shape();
      pump(100);
      WALK_ROUTE("routing/kiss-start-holds-the-word", -2);
      must_not_show("routing/kiss-start-holds-the-word", tr(STR_L_TYPE_PROMPT));
      draw_kiss_last_two();
      pump(40);
      WALK_ROUTE("routing/slow-kiss", WDR_DECOY);
      pump_phase(f0);
    }

    // KISS is read on the whole drawing, the tap included, before the tap is
    // taken off: with a word drawn like K, I, S (the word screen refuses it,
    // so it is stored directly here), that word and a dot where the last S
    // goes reads as KISS and opens the decoy, never the keyboard.
    {
      const unsigned long f0 = g_pumped;
      lock_to_menu();
      g_last_unlock_kind = -2;
      if (!kis_word_store()) {
        printf("FAIL: routing/kis-then-dot: could not store the word\n");
        g_walk_fails++;
      }
      draw_kis();
      touch(500, 210); pump(3); release(); pump(4);
      pump(90);
      WALK_ROUTE("routing/kis-then-dot", WDR_DECOY);
      must_not_show("routing/kis-then-dot", tr(STR_L_TYPE_PROMPT));
      owner_word_store();
      pump(200);
      pump_phase(f0);
    }

    // A second tap inside the wait is read with the first still in the
    // drawing: the word and two dots is not the word, and nothing opens.
    {
      const unsigned long f0 = g_pumped;
      lock_to_menu();
      g_last_unlock_kind = -2;
      owner_word_store();
      draw_own_letters();
      touch(620, 240); pump(3); release(); pump(3);
      g_last_unlock_kind = -2;          // the first tap's lift read the word
      touch(650, 240); pump(3); release(); pump(3);
      pump(90);
      WALK_ROUTE("routing/word-two-taps", -2);
      must_not_show("routing/word-two-taps", tr(STR_L_TYPE_PROMPT));
      pump(200);                        // the collector's 3s idle clear
      draw_owner_word();                // ...and then the word opens again
      WALK_ROUTE("routing/word-two-taps, rest, word", WDR_REAL);
      WALK_FINISH_LOGIN();
      pump_phase(f0);
    }

    // A stroke after the word, before the tap, spoils it: the drawing is
    // judged whole.
    lock_to_menu();
    g_last_unlock_kind = -2;
    owner_word_store();
    draw_own_letters();
    mark_line();
    finish_tap();
    pump(83);    // 90 less the tap's 7: later frames keep their phase
    must_not_show("routing/word-then-stroke", tr(STR_L_TYPE_PROMPT));

    // Something that is neither opens nothing at all.
    pump(200);                          // the collector's 3s idle clear
    lock_to_menu();
    g_last_unlock_kind = -2;
    mark_line(); mark_slash();
    pump(90);
    if (g_last_unlock_kind != -2) {
      printf("FAIL: routing/neither: a wrong draw routed %d\n", g_last_unlock_kind);
      g_walk_fails++;
    }
    must_not_show("routing/neither", tr(STR_L_TYPE_PROMPT));
    pump(200);

    // With a YubiKey set, the word needs the owner's key as well: without it
    // the word opens the decoy, the same as KISS.
    {
      kiss_duress_key_t rec;
      uint8_t cred[32], hsalt[32], ans[32];
      memset(cred, 7, sizeof cred); memset(hsalt, 8, sizeof hsalt);
      memset(ans, 9, sizeof ans);
      if (kiss_duress_key_make(&rec, cred, sizeof cred, hsalt, ans,
                               "xpub-walk", kiss_trng_fill) != 0 ||
          kiss_duress_key_set(WDK_ON, &rec) != 0) {
        printf("FAIL: routing/yubikey: could not store a record\n");
        g_walk_fails++;
      }
      kiss_duress_key_seen(false);
      lock_to_menu();
      g_last_unlock_kind = -2;
      draw_owner_word();
      WALK_ROUTE("routing/word-no-key", WDR_DECOY);
      must_not_show("routing/word-no-key", tr(STR_L_TYPE_PROMPT));

      kiss_duress_key_seen(true);
      lock_to_menu();
      g_last_unlock_kind = -2;
      draw_cover();
      WALK_ROUTE("routing/kiss-with-key", WDR_DECOY);

      lock_to_menu();
      g_last_unlock_kind = -2;
      draw_owner_word();
      WALK_ROUTE("routing/word-with-key", WDR_REAL);
      WALK_FINISH_LOGIN();
      kiss_duress_key_seen(false);
      (void)kiss_duress_key_set(WDK_OFF, NULL);
    }
    // One frame more, so the rest of the walk keeps its phase against the
    // input poll, which comes round every three frames. Without it every
    // later press photographed mid fade lands on another shade of the wash
    // and the contrast gate counts each shade as a new pairing.
    pump(1);
    printf("ok: KISS opens the decoy, the owner's word the keyboard\n");

    // ---- two taps, and only where the coins are not real --------------------
    //
    // Reachable from no unit test for the same reason the routing above is not:
    // the network condition and the corner both live in main.c. cw_quick_tap
    // itself is under test in sim/test_coverword.c; what this proves is that
    // the panel, the collector and kiss_testnet() are wired to it.
    {
      lock_to_menu();
      pump(4);
      quick_tap(); quick_tap();
      // 50 on the 3.5in. Its hand-off runs at half length (WT_MOTION_MS), so at
      // 40 the save landed mid crossfade instead of mid decrypt: the code and
      // the chip it fades into, both lit on the same pixels.
      pump(KISS_NARROW ? 50 : 40);
      uint8_t fp[4];
      kiss_ui_last_fp(fp);
      if (!(fp[0] || fp[1] || fp[2] || fp[3])) {
        printf("FAIL: two taps on testnet opened nothing\n");
        g_walk_fails++;
      }
      must_not_show("quicktap/no-keyboard", tr(STR_L_TYPE_PROMPT));
      save("/tmp/sim_quick_unlock.ppm");   // the home, opened by two taps

      // MAINNET: the corner is not a door, it is the game. One tap starts
      // Fruit Island exactly as it always has, and the pair opens nothing --
      // which is the only property here worth a device holding real coins.
      lock_to_menu();
      kiss_set_network(KISS_NET_MAIN);
      pump(4);
      quick_tap(); quick_tap();
      pump(40);
      kiss_ui_last_fp(fp);
      if (fp[0] || fp[1] || fp[2] || fp[3]) {
        printf("FAIL: two taps opened the signer on MAINNET\n");
        g_walk_fails++;
      }
      save("/tmp/sim_quick_mainnet.ppm");  // the game, started by the first tap
      kiss_set_network(KISS_NET_TESTNET);

      // The first tap started a game, so come back the way the walk already
      // does: let the fruit fall unsliced, then the MENU button.
      for (int i = 0; i < 700; i++) pump(1);
      touch(682, 57); pump(3); release(); pump(120);

      // Hand the walk back the session the rest of it expects.
      draw_owner_word();
      type_pass9();
      touch(725, 430); pump(3); release(); pump(25);
      tap_str(STR_L_TAP_TO_OPEN, 3, 12);
      pump(120);
      printf("ok: two taps open a testnet signer and nothing on mainnet\n");
    }


    // ---- the RECOVER screen vs the lock, with a live session under it ----
    //
    // The screen that says the staged words in RAM are the last copy there is
    // hangs off the active screen and was on neither of main.c's lists, so
    // with a session open the game kept reading the glass underneath it: the
    // corner tap locked instantly, the tile bands opened Sign or Settings
    // under the words, and five untouched minutes of reading it ended in
    // kiss_lock() -- the identical parenting bug the FIRMWARE screen already
    // paid for, on the one screen whose job is to be read slowly.
    //
    // Here and not at the leaf near the end of the walk: the leaf runs
    // post-lock, where s_wallet_on is already false and every assert below
    // would pass on the broken code too. This is the last window where the
    // home is genuinely open, same as the stroke-budget block that follows.
    {
      uint8_t fp0[4], fp1[4];
      kiss_ui_test_recover_screen();
      pump(40);

      // A tap in the first tile band must not open the Sign chooser under it.
      touch(130, 240); pump(3); release(); pump(12);
      if (kiss_sign_active()) {
        printf("FAIL: a tile opened the Sign chooser under the recover screen\n");
        g_walk_fails++;
        kiss_sign_close(); pump(20);
      }

      // Five untouched minutes must not lock. kiss_lock() and nothing else on
      // this path zeroes the open session's fingerprint, so that is the probe:
      // a frame of this screen looks correct locked or not.
      kiss_ui_last_fp(fp0);
      pump(20000);                                   // 320s > 300s, untouched
      kiss_ui_last_fp(fp1);
      if (!(fp0[0] || fp0[1] || fp0[2] || fp0[3]) ||
          memcmp(fp0, fp1, sizeof fp0) != 0) {
        printf("FAIL: idle auto-lock fired with the recover screen up\n");
        g_walk_fails++;
      }
      must_show("recover/idle", tr(STR_L_RECOVER_T));

      // The corner lock must not fire through it either.
      touch(44, 44); pump(3); release(); pump(20);
      kiss_ui_last_fp(fp1);
      if (!(fp1[0] || fp1[1] || fp1[2] || fp1[3])) {
        printf("FAIL: the corner tap locked through the recover screen\n");
        g_walk_fails++;
      }

      // SHOW WORDS opens the ordinary words screen reading the staged copy.
      // Five untouched minutes of transcription must not tear it down: the
      // registered kiss_info close would delete the one screen naming the
      // words, and the lock would strand the last copy in silent RAM.
      tap_str(STR_I_SHOW_WORDS, 3, 12);              // SHOW WORDS
      if (!kiss_info_active()) {
        printf("FAIL: SHOW WORDS did not open the words screen\n");
        g_walk_fails++;
      }
      pump(20000);                                   // untouched, mid-copy
      if (!kiss_info_active()) {
        printf("FAIL: auto-lock tore down the words screen opened from "
               "recover; the staged copy is stranded\n");
        g_walk_fails++;
      } else {
        tap_str(STR_C_BACK, 3, 20);                    // BACK -> recover again
        must_show("recover/back", tr(STR_L_RECOVER_T));
      }

      kiss_ui_test_recover_close();
      pump(40);
      printf("ok: the recover screen owns the glass and the clock\n");
    }

    // ---- the deadline on an ordinary login, fingerprint screen up ----
    //
    // TAP TO OPEN commits with whatever s_pass holds. A wipe that left the
    // fingerprint screen standing would let that tap open a wallet derived
    // from an EMPTY passphrase under a fingerprint computed from the typed
    // one -- so expiry has to drop the screen back to the keyboard, and the
    // tap that would have opened lands on keys instead.
    {
      lock_to_menu();
      pump(200);
      draw_owner_word();
      type_pass9();                                   // the wallet's passphrase
      touch(725, 430); pump(3); release(); pump(25);  // OK -> fingerprint
      pump(8200);                                     // 131s; nobody confirms
      must_not_show("idle-wipe/fp", tr(STR_L_TAP_TO_OPEN));
      must_show("idle-wipe/fp-prompt", tr(STR_L_TYPE_PROMPT));
      touch(46, 278);  pump(3); release(); pump(3);   // 'a', typed fresh
      touch(725, 430); pump(3); release(); pump(25);  // OK -> fingerprint
      tap_str(STR_L_TAP_TO_OPEN, 3, 12);              // TAP TO OPEN -> home
      pump(120);
      printf("ok: the idle deadline wipes the entry and drops the "
             "fingerprint screen\n");
    }

    // ---- the stroke budget, end to end ----
    //
    // The cover reads the word as its last stored.strokes strokes, all of
    // them, so a word longer than the template holds could be written twice
    // and saved and then never open anything. The word screen refuses it
    // instead, and a word of exactly the budget enrols and opens.
    //
    // Inside this block on purpose: this is the last point in the walk where
    // the home is genuinely open, and lock_to_menu is a no-op after it.
    {
      pump(20);
      kiss_word_ui_open(lv_screen_active(), NULL);
      pump(20);
      draw_thirteen_strokes();
      tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> refused, stays here
      must_show("gword/too-long", tr(STR_WI_REF_LONG));
      save("/tmp/sim_gword_toolong.ppm");
      draw_twelve_strokes();
      tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> once more
      draw_twelve_strokes();
      tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> the stop screen
      slide_fire(STR_WI_HOLD);           // SLIDE TO SAVE -> saved
      save("/tmp/sim_gword_manystroke.ppm");          // YOUR WORD IS SET
      tap_str(STR_C_OK, 3, 8);   // OK -> back to the home

      lock_to_menu();
      g_last_unlock_kind = -2;
      draw_twelve_strokes();
      finish_tap();
      pump(83);    // 90 less the tap's 7: later frames keep their phase
      if (g_last_unlock_kind != WDR_REAL) {
        printf("FAIL: a twelve stroke word enrolled and then routed %d, "
               "expected WDR_REAL (%d)\n", g_last_unlock_kind, WDR_REAL);
        g_walk_fails++;
      }
      WALK_FINISH_LOGIN();
      owner_word_store();
      pump(200);
      printf("ok: a word past the stroke budget is refused, one at it opens\n");
    }

    // Identical expectations for both configurations is the whole test: if
    // either arm ever needs a different one, the fork is back.
    // No restore needed after the loop: each pass ends on the open home the
    // walk expects, because the login completion sits inside it.
  }

  // preview the SD-insert indicator (device polls this; sim just sets the text)
  sim_home_status("SD card ready");
  lv_obj_invalidate(lv_screen_active()); lv_refr_now(NULL); pump(4);
  save("/tmp/sim_sd_ready.ppm");
  sim_home_status(""); lv_refr_now(NULL); pump(2);   // clear so later frames are unaffected

  // step 4: Receive (address #0 QR, next -> #1) and watch-only Export
  // No sim_tile_press.ppm any more: the home tiles draw nothing on press, so a
  // frame taken between touch and release is a picture of the home screen and
  // check_sim_taps would rightly call it a dead interaction.
  touch(310, 240); pump(3); release(); pump(6);     // Receive tile
  save("/tmp/sim_recv.ppm");                        // THIS ADDRESS, the landing tab
  // The page's [ ? ]: the lane replaced by the explainer, and back out by
  // the mark. help_seen is put back afterwards so every later frame keeps
  // its meaning -- the KEYS stop further down is the walk's canonical
  // first-run hint and its band must still read as a first run.
  touch(720, 85); pump(3); release(); pump(45);   // 45: the fact rows land on the stagger
  save("/tmp/sim_recv_what.ppm");
  must_show("recv/help head", tr(STR_R_HELP_HEAD));
  // BACK WHILE THE [ ? ] IS OPEN SHUTS THE EXPLAINER AND KEEPS THE PAGE.
  // It used to run the page's own back and land on the home screen -- two
  // steps for one press, and the address being read was gone with it. The
  // same control behaves the same way on SETTINGS and on the SIGN chooser,
  // which is where the bench found it; all three guard their own back now.
  // Asserted by what is on the glass after the press: this page's action row,
  // which the home screen does not carry.
  tap_str(STR_C_BACK, 3, 45);
  must_show("recv/BACK shuts the ? and stays", tr(STR_R_NEXT_ADDR));
  touch(720, 85); pump(3); release(); pump(45);   // reopen, to leave as found
  must_show("recv/help head after BACK", tr(STR_R_HELP_HEAD));
  touch(720, 85); pump(3); release(); pump(45);   // 45 outlasts the exit stagger
  must_show("recv/help closed", tr(STR_R_NEXT_ADDR));
  // VIEWING AN ADDRESS IS NOT USING IT, so walking forward and coming back
  // lands where it landed before. A session high-water mark that any viewed
  // index raised used to seed the next open, so reading #5 moved the landing
  // to #6 for good -- reported from the bench as selecting an UNUSED #1,
  // leaving to the main menu and returning to #6. Skipped indices are holes a
  // coordinator has to scan across and it stops after twenty, so a page that
  // walks itself forward on every read can push funds past that window.
  {
    char landed[48], again[48];
    snprintf(landed, sizeof landed, tr(STR_R_ADDR_N_FMT), 0u);
    must_show("recv/lands on the first unused", landed);
    tap_str(STR_R_NEXT_ADDR, 3, 20);
    tap_str(STR_R_NEXT_ADDR, 3, 20);
    snprintf(again, sizeof again, tr(STR_R_ADDR_N_FMT), 2u);
    must_show("recv/walks forward", again);
    tap_str(STR_C_BACK, 3, 20);                    // out to the home screen
    touch(310, 240); pump(3); release(); pump(30); // and back into RECEIVE
    must_show("recv/returns to the first unused", landed);
  }
  wt_help_seen_set(false);
  // The flex strip sizes its brackets to the words, so the tabs are tapped
  // by their labels rather than by a pitch that no longer exists.
  tap_str(STR_R_TAB_SP, 3, 40);                     // SILENT tab
  save("/tmp/sim_recv_sptab.ppm");                  // two lines and the sentence
  // The stroke reaches [ ? ] here too: past SILENT opens the explainer, a
  // right stroke on it comes back to the tab it left. help_seen is dropped
  // again afterwards, for the reason the toggle stop above gives.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("recv/swipe past silent opens help", tr(STR_R_HELP_HEAD));
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("recv/swipe closes help", tr(STR_R_SP_ADDR_CAP));
  wt_help_seen_set(false);
  // The SCAN KEY line is a DOOR again -- to the one consent flow, which lives
  // in kiss_info beside the KEYS launcher. The gate must open, and CANCEL
  // must land back on this tab, not on the landing tab.
  touch(400, 353); pump(3); release(); pump(15);    // SCAN KEY row -> the gate
  save("/tmp/sim_recv_spgate.ppm");
  must_show("recv/sp-scan-door", tr(STR_K_SPGATE_SENT));
  tap_str(STR_C_CANCEL, 3, 45);                     // CANCEL -> back to SILENT
  must_show("recv/sp-tab-back", tr(STR_R_SP_ADDR_CAP));
  touch(400, 153); pump(3); release(); pump(6);     // SILENT ADDRESS -> SP view
  save("/tmp/sim_recv_sp.ppm");                     // folded text + largest receive QR
  touch(196, 248); pump(3); release(); pump(6);     // QR -> full-screen scan view
  save("/tmp/sim_recv_sp_zoom.ppm");
  touch(763, 35); pump(3); release(); pump(6);      // close zoom, exact state preserved
  touch(520, 166); pump(3); release(); pump(6);     // folded address itself -> full
  save("/tmp/sim_recv_sp_full.ppm");
  tap_str(STR_R_SP_SHOW_SHORT, 3, 6);     // SHOW SHORT -> folded default
  touch(730, 50); pump(3); release(); pump(30);     // ? -> sp1/bc1p explanation
  save("/tmp/sim_recv_sp_help.ppm");
  tap_str(STR_C_OK, 3, 6);     // OK closes the explanation
  tap_str(STR_C_BACK, 3, 6);     // BACK from SP -> RECEIVE, still on tab 3
  tap_str(STR_R_ALL_ADDR, 3, 40);                   // ALL ADDRESSES tab
  save("/tmp/sim_recv_list.ppm");                   // four lines and the count
  // Mid-flight: the second tab change is photographed before it settles, so
  // one frame in the repo shows a line risen with its rule still drawing.
  tap_str(STR_R_TAB_THIS, 3, 4);
  save("/tmp/sim_recv_tabmid.ppm");
  pump(40);
  tap_str(STR_R_ALL_ADDR, 3, 40);                   // back to the list
  // The deck. The scroll window, its settle correction and the arrow chips
  // all went with the swipe pass: a stroke turns the page of three, so the
  // walk strokes it for real -- left is later addresses, and the count line
  // is the only position indicator (34 pages is too many dots).
  char anb[32];
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(30);
  snprintf(anb, sizeof anb, tr(STR_R_ADDR_N_FMT), 3);
  must_show("recv/swipe page2", anb);               // #3 leads the second page
  save("/tmp/sim_recv_scrolled.ppm");               // reused name: now page 2
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(30);
  snprintf(anb, sizeof anb, tr(STR_R_ADDR_N_FMT), 6);
  must_show("recv/swipe page3", anb);
  save("/tmp/sim_recv_page2.ppm");                  // reused name: now page 3
  // Two strokes back to page 1...
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(30);
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(30);
  snprintf(anb, sizeof anb, tr(STR_R_ADDR_N_FMT), 0);
  must_show("recv/swipe back to page1", anb);
  // ...and one more RIGHT: page 1 is the deck's left edge inside this tab,
  // so the stroke crosses the tab boundary onto THIS ADDRESS.
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(40);
  // The index caption, not the compare line. That line is gone: it was an
  // instruction about a different job standing where the address block's
  // expand mark should have been, and a needle on copy dies the day the copy
  // does. STR_R_ADDR_N_FMT is a format, so the needle is the tab's own state
  // word beside it.
  must_show("recv/deck crossed to tab 0", tr(STR_R_ENLARGE));
  save("/tmp/sim_recv_deck_home.ppm");
  tap_str(STR_R_ALL_ADDR, 3, 40);       // back in by the strip: remembered page
  // A line HELD, so one frame shows the accent rail and the pressed wash --
  // the entire affordance of a row with no border. The release is the tap that
  // opens it, so this is the same gesture the next frame is the result of:
  // there is no way to photograph a press without eventually completing it.
  touch(400, 204); pump(12);
  save("/tmp/sim_recv_held.ppm");
  release(); pump(40);                              // -> that address on tab 1
  save("/tmp/sim_recv_detail.ppm");                 // QR + address + lamp + path
  // The address itself folds: one tap shows the whole thing in grouped fours
  // with the lit tail, one tap folds it back. The only full-address text
  // render on the device.
  touch(500, 170); pump(3); release(); pump(20);    // fold -> whole
  save("/tmp/sim_recv_addr_full.ppm");
  touch(500, 190); pump(3); release(); pump(20);    // whole -> fold
  touch(156, 228); pump(3); release(); pump(6);     // QR card -> zoom
  save("/tmp/sim_recv_zoom.ppm");
  touch(763, 35); pump(3); release(); pump(6);      // close zoom
  touch(156, 353); pump(3); release(); pump(6);     // TAP TO ENLARGE -> the same zoom
    save("/tmp/sim_recv_zoom_line.ppm"); // same zoom by design; must be identical
  touch(763, 35); pump(3); release(); pump(6);      // close zoom
  // The caption is the way INTO the list now -- there is no popover -- and the
  // list lands on the page holding the selected index with that row ticked.
  touch(350, 128); pump(3); release(); pump(40);    // ADDRESS #N -> ALL ADDRESSES
  save("/tmp/sim_recv_pick.ppm");                   // the list, on the right page
  touch(400, 204); pump(3); release(); pump(40);    // pick a row -> back on tab 0
  // 40, not 30. wt_card_intro staggers its children over 560ms and pump(30)
  // is 480, so the frame was caught mid-travel and the term line measured a
  // pixel into the action band -- a CONTENT finding that looks exactly like a
  // layout bug and is a walk that photographed too early. Same 560ms that
  // caught the outgoing pane on another stop.
  touch(500, 360); pump(3); release(); pump(40);   // the path digits -> explainer
  save("/tmp/sim_recv_path_help.ppm");
  tap_str(STR_C_OK, 3, 6);
  tap_str(STR_R_NEXT_ADDR, 3, 8);     // NEXT ADDRESS -> next unused index
  save("/tmp/sim_recv1.ppm");
  {  // VERIFY: own, valid-but-not-found, wrong-network, invalid, then own SP.
    tap_str(STR_R_VERIFY, 3, 6);   // VERIFY action -> raw scan screen
    // TESTNET, because the walk is on testnet here. This was the mainnet form
    // of the same key, so the frame named "yes" rendered WRONG NETWORK -- the
    // same red screen sim_vfy_wrong_net.ppm already photographs, published
    // under a caption promising green. The URI wrapper and the amount param
    // stay: stripping those is what vfy_norm is for and this is where it is
    // exercised.
    const char *good = "BITCOIN:TB1QCR8TE4KR609GCAWUTMRZA0J4XV80JY8Z3Q00?amount=0.001";
    kiss_scan_inject(good, strlen(good)); pump(6);
    save("/tmp/sim_vfy_yes.ppm");
    must_show("verify/yours", tr(STR_R_YOURS));
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);   // SCAN ANOTHER
    // EVERY PAYLOAD BELOW IS A REAL ADDRESS, and until they were, two of these
    // three frames were photographing each other's verdict.
    //
    // kiss_address_validate is REAL on the device and a stub in this file:
    // libwally parses the string, the stub reads the prefix and the length.
    // Hand both a made-up "bc1qnotmineatall..." and they disagree completely --
    // the stub calls it a mainnet address and draws WRONG NETWORK, libwally
    // sees o and i, which bech32 does not have, and draws INVALID ADDRESS. So
    // the frame named "no" was the wrong-network screen, the frame named
    // "wrong_net" was the not-found screen, both had been published under
    // captions promising the other, and nothing here asserted a verdict to
    // notice. The save() was the whole test.
    //
    // The fix is not a cleverer stub. It is fixtures that are VALID, so both
    // validators reach the same answer and the picture is the device's: the
    // BIP173 test vectors, one per chain, neither of them ours. Every stop
    // states the verdict it is standing on.
    const char *not_ours = "tb1qw508d6qejxtdg4y5r3zarvary0c5xw7kxpjzsx";
    kiss_scan_inject(not_ours, strlen(not_ours)); pump(6);
    save("/tmp/sim_vfy_no.ppm");
    {
      // The depth is kiss_recv.c's VFY_SCAN_DEPTH, mirrored. If it moves, this
      // needle stops matching, which is the right way round for a number the
      // screen makes a claim about.
      char want[80];
      snprintf(want, sizeof want, tr(STR_R_NOT_FOUND_FMT), 100u);
      must_show("verify/searched and missed", want);
    }
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);   // SCAN ANOTHER
    const char *wrong_net = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";
    kiss_scan_inject(wrong_net, strlen(wrong_net)); pump(6);
    save("/tmp/sim_vfy_wrong_net.ppm");
    must_show("verify/wrong network", tr(STR_R_WRONG_NET));
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);   // SCAN ANOTHER
    const char *invalid = "not-an-address";
    kiss_scan_inject(invalid, strlen(invalid)); pump(6);
    save("/tmp/sim_vfy_invalid.ppm");
    must_show("verify/invalid", tr(STR_R_INVALID));
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);   // SCAN ANOTHER
    // our OWN silent-payment address: 117 chars, longer than any bc1/tb1.
    //
    // The TESTNET one, for the same reason the address above it is testnet.
    // This was the mainnet form, which on this leg is not ours and not even
    // this network -- so the frame captioned "our own silent payment address"
    // was a third copy of the wrong-network screen, and the branch it exists
    // to cover, an sp address matched against the one we derive, had never
    // been drawn. The assertion under it is what stops that coming back.
    const char *sp = "tsp1qqdpels3srq45dlezqvk20t3dlueftry6p5thc7msjm0s6jm3g84jz"
                     "q5rxzzunfck6d45va2jcqxk429agt3e4klf3vzmcgp3zqthryhhqgnz4k3n";
    kiss_scan_inject(sp, strlen(sp)); pump(6);
    save("/tmp/sim_vfy_sp.ppm");
    must_show("verify/silent payment is ours", tr(STR_R_YOURS));

    // A coordinator's usage payload, which rides in the SAME square as the
    // address. The fingerprint is read rather than written down: a literal
    // would stop matching the moment the walk opened a different session, and
    // it would fail as a passing test of the "other keys" branch rather than as
    // a failing test of this one.
    uint8_t ufp[4];
    kiss_ui_last_fp(ufp);
    char um[160];
    snprintf(um, sizeof um, "KISSU1 %02X%02X%02X%02X %d %d 29 1234567 %s",
             ufp[0], ufp[1], ufp[2], ufp[3],
             kiss_testnet() ? 1 : 0, kiss_script(),
             "TB1QCR8TE4KR609GCAWUTMRZA0J4XV80JY8Z3Q00");
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);
    kiss_scan_inject(um, strlen(um)); pump(6);
    save("/tmp/sim_vfy_usage.ppm");          // ownership answered AND usage recorded

    // The same square again. Nothing may move: the height gate has already seen
    // this one, and a re-scan that silently rolled the badge back would be the
    // privacy-harmful direction.
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);
    kiss_scan_inject(um, strlen(um)); pump(6);
    save("/tmp/sim_vfy_usage_again.ppm");

    // Someone else's coordinator. The ownership answer must still land -- that
    // is what the owner came for and it needs nothing from the payload.
    char umx[160];
    snprintf(umx, sizeof umx, "KISSU1 00112233 %d %d 5 2000000 %s",
             kiss_testnet() ? 1 : 0, kiss_script(),
             "TB1QCR8TE4KR609GCAWUTMRZA0J4XV80JY8Z3Q00");
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);
    kiss_scan_inject(umx, strlen(umx)); pump(6);
    save("/tmp/sim_vfy_usage_other.ppm");

    // THE FIFTH VERDICT: a check that could not run.
    //
    // vfy_find used to answer a failed derivation with the same 0 it answers an
    // exhausted range with, and the screen then printed NOT FOUND IN FIRST 100
    // ADDRESSES -- a count, from a search that had made as few as none. The
    // session going away underneath is the way that happens, and it is the case
    // where being told "not found" is worst: it reads as an answer about the
    // address.
    //
    // The same switch the locked RECEIVE stops use, held over one scan. The
    // address is ours, which is the point: with keys it is THIS ADDRESS IS
    // YOURS, and without them the honest screen is neither that nor a miss.
    //
    // A REAL address, not ours. The fixture here was the stub's own derived
    // string, which the hardened validator above correctly calls malformed --
    // so this stop would have drawn INVALID ADDRESS and quietly stopped
    // covering the branch it was written for. Ownership is not the subject:
    // the search never runs, and what the screen must not do is answer.
    tap_str(STR_R_SCAN_ANOTHER, 3, 6);
    s_sim_session_locked = 1;
    kiss_scan_inject(not_ours, strlen(not_ours)); pump(6);
    save("/tmp/sim_vfy_nokeys.ppm");
    must_show("verify/the check could not run", tr(STR_R_CHECK_FAIL));
    {
      // Formatted, or the needle carries a literal %u and can never match --
      // which would make a must_not_show pass for the wrong reason forever.
      char miss[256];
      snprintf(miss, sizeof miss, tr(STR_R_NOT_FOUND_B), 100u);
      must_not_show("verify/no bounded miss without a search", miss);
    }
    s_sim_session_locked = 0;

    tap_str(STR_C_DONE, 3, 6);   // DONE -> Receive
  }
  // The USED lamp, which nothing in the walk reaches on its own: an address is
  // marked used by SIGNING a spend from it, three steps later and on a
  // different key set. So it had no picture anywhere in the repo, and it is
  // the state that matters -- UNUSED is the happy default nobody has to read.
  //
  // Mark one, reopen so the landing index is past it, then step BACK through
  // the list onto the marked one. That exercises the route an owner takes to
  // reach a used address as well as the lamp it lights.
  {
    uint8_t fp[4];
    kiss_ui_last_fp(fp);
    kiss_usage_mark(fp, kiss_testnet() ? 1 : 0, kiss_script(), 10);
    tap_str(STR_C_BACK, 3, 6);                       // -> home
    touch(310, 240); pump(3); release(); pump(20);   // Receive: lands on #11
    touch(350, 128); pump(3); release(); pump(40);   // ADDRESS #11 -> the list
    save("/tmp/sim_recv_pick_used.ppm");             // #9 and #10 read USED
    touch(400, 204); pump(3); release(); pump(40);   // pick #9, the first row
    save("/tmp/sim_recv_used.ppm");                  // the amber lamp and its line
    tap_str(STR_R_ALL_ADDR, 3, 40);                  // ALL ADDRESSES, mixed states
    save("/tmp/sim_recv_list_used.ppm");
    kiss_usage_wipe();                               // leave the walk as it was
    tap_str(STR_R_TAB_THIS, 3, 40);                  // back to THIS ADDRESS
  }
  // And the same lamp once a COORDINATOR has spoken: their number wins when it
  // is larger, because this signer has no chain view and theirs does.
  save("/tmp/sim_recv_told.ppm");   // the chip, now that a coordinator has spoken
  tap_str(STR_C_BACK, 3, 4);     // BACK (leftmost now) -> home
  touch(680, 60); pump(3); release(); pump(40);     // fingerprint chip -> education card
  save("/tmp/sim_home_fp.ppm");
  touch(400, 414); pump(3); release(); pump(6);     // OK closes the card
  // 45, not 6. The lines rise and their VALUES land behind them on a delay --
  // the handoff's motion 4 and 5 -- so six frames photographs a screen whose
  // captions have arrived and whose values are still at opacity zero. The
  // frame looked like a rendering fault and was really a frame taken early,
  // which is the second time that has happened on this walk.
  // NO COORDINATOR HAS SPOKEN at this point -- the recv test wiped its usage
  // record on the way out -- so the tile does not open KEYS at all. It goes
  // straight to PAIR COORDINATOR, which is the screen an owner in that state
  // came for. The stop exists because that forward is a real behaviour and
  // nothing else on the walk exercises it.
  touch(490, 240); pump(3); release(); pump(45);    // KEYS tile -> the QR direct
  save("/tmp/sim_winfo_unpaired.ppm");
  // By the TAB, not by the SHOW IT TO head: the head is gone and the strip
  // is the answer to "show it to whom". "Sparrow" is on no other screen.
  must_show("keys/unpaired goes to pairing", tr(STR_I_APP_DESKTOP));
  // And BACK from it leaves for HOME rather than landing on the page that
  // just forwarded here. If this ever regresses the walk hangs on a bounce
  // rather than failing, so the needle is a HOME string.
  tap_str(STR_C_BACK, 3, 45);
  must_show("keys/unpaired back goes home", tr(STR_H_FINGERPRINT));
  {
    // Give this signer a coordinator's word -- the same store RECEIVE's lamp
    // reads -- so the page itself renders from here on.
    uint8_t cfp[4];
    kiss_ui_last_fp(cfp);
    kiss_usage_chain_set(cfp, kiss_testnet() ? 1 : 0, kiss_script(), -1, 1);
  }
  touch(490, 240); pump(3); release(); pump(45);    // Wallet tile -> section home
  // ONE PAGE, no tab strip. THIS SIGNER held a read-only copy of two SETTINGS
  // rows and of RECEIVE's first address, so it went; what is left is how a
  // coordinator comes to watch these keys.
  save("/tmp/sim_winfo_coord.ppm");
  must_show("keys/paired page", tr(STR_K_CAP_PAIRING));
  // The [ ? ]: the content lane replaced by the page's explainer, and the
  // first-run hint stopped for good (this is the walk's first open).
  touch(720, 85); pump(3); release(); pump(45);   // 45: the fact rows land on the stagger
  save("/tmp/sim_winfo_what.ppm");
  must_show("keys/help head", tr(STR_K_HELP_HEAD));
  touch(720, 85); pump(3); release(); pump(45);     // [ ? ] again -> the rows
  // The stroke still reaches the explainer, which is the only other thing on
  // this page: left opens it, right comes back.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("keys/swipe opens help", tr(STR_K_HELP_HEAD));
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("keys/swipe closes help", tr(STR_K_CAP_PAIRING));
  touch(400, 150); pump(3); release(); pump(6);     // PAIRING -> PAIR COORDINATOR
  save("/tmp/sim_pair.ppm");                        // descriptor (Sparrow) active
  // The code's own centre. It moved into a split card and back out again
  // while this screen was being reworked, and a stale coordinate here lands on
  // nothing: the zoom never opens, the frame below photographs the page it was
  // already on, and the taps after it walk a screen the walk thinks it left.
  touch(198, 246); pump(3); release(); pump(6);     // descriptor QR -> zoom
  save("/tmp/sim_pair_zoom.ppm");
  touch(763, 35); pump(3); release(); pump(6);      // close zoom
  // BY THE TAB'S OWN WORD. The two 175x60 panes are the chrome strip's tab
  // deck now, and a coordinate aimed where the MOBILE pane used to be lands
  // on the QR card instead -- which opens the zoom and derails everything
  // after it, silently, because a tap that opens the wrong thing still hits
  // something.
  tap_str(STR_I_APP_MOBILE, 3, 6);                  // BlueWallet tab
  save("/tmp/sim_pair_bw.ppm");
  // The page's own [ ? 2 ], where the section chip beside SHOW TO used to be:
  // DESCRIPTOR and FINGERPRINT, the two words this page is about, as rows
  // that open. Pinned by its RIGHT edge to 752 on the chrome strip.
#if KISS_NARROW
  // On the title's row on the 3.5in, where the page moved it when the code
  // took the strip row's left; the old point is BlueWallet's tab there.
  touch_at(SX(752) - 20, 20); pump(3); release(); pump(30);
#else
  touch(720, 85); pump(3); release(); pump(30);
#endif
  save("/tmp/sim_pair_help.ppm");
  // By the VALUE: DESCRIPTOR is also the KEYS explainer's third caption
  // now, and a needle two keys share passes on whichever shows either.
  must_show("pair/terms", tr(STR_T_WATCH_VAL));
  // PRIVATE KEY open: the word this device says on every screen, and the
  // only one a reader could not look up here until now. Pairing is where it
  // matters -- this is the page that sends the OTHER half out.
  tap_str(STR_T_KEY_CAP, 3, 30);
  save("/tmp/sim_pair_term_key.ppm");
  must_show("pair/private key", tr(STR_T_KEY_PLAIN));
  tap_str(STR_T_KEY_CAP, 3, 30);                    // closed again
  // DESCRIPTOR's page two: the artefact itself, in blocks. By its CAPTION,
  // not by a row centre: the centre moved the day PRIVATE KEY joined this
  // page and took the next four taps with it, because a coordinate knows
  // nothing about how many rows are above it.
  tap_str(STR_T_WATCH_CAP, 3, 30);
  tap_str(STR_H_MORE, 3, 25);
  save("/tmp/sim_pair_desc2.ppm");                  // the whole descriptor
  must_show("pair/descriptor page two", tr(STR_T_WATCH_P2_HEAD));
  tap_str(STR_C_BACK, 3, 25);                       // BACK -> the term list
  tap_str(STR_C_BACK, 3, 20);                       // BACK -> the QR page
  // Page two: the import steps plus the address proof. It is the page the
  // owner actually follows, so it gets walked and rendered like any other.
  tap_str(STR_R_NEXT, 3, 6);     // NEXT -> HOW TO PAIR
  save("/tmp/sim_pair_steps.ppm");
  {
    // THE VERIFY CONTROL'S SEAM, and the seam is the whole reason this stop
    // exists. The card has told an owner to prove the import by scanning the
    // coordinator's first address since the day it was written; the band now
    // carries the control that does it, and the tap crosses two screen owners
    // -- kiss_info deletes its own screen and kiss_recv hands the glass
    // straight to the camera. Every use-after-free this file has caught lived
    // in a handoff exactly that shape.
    //
    // Nothing is saved. The four verdict screens past the scanner are already
    // photographed from RECEIVE, and a fifth copy of one of them would be a
    // frame in 21 locales that answers a question already answered.
    tap_str(STR_R_VERIFY, 3, 8);        // VERIFY -> the raw scan screen
    // Deliberately not an address: this stop is about the handoff, and the
    // INVALID verdict is the one answer that does not depend on which chain
    // the walk happens to be standing on.
    const char *junk = "not-an-address";
    kiss_scan_inject(junk, strlen(junk)); pump(6);
    must_show("pair/verify reaches the scan", tr(STR_R_INVALID));
    tap_str(STR_C_DONE, 3, 8);          // DONE -> RECEIVE, the scan's own way out
    must_show("pair/verify lands on receive", tr(STR_R_TAB_THIS));
    tap_str(STR_C_BACK, 3, 8);          // BACK -> home
    // Back to where the excursion started, by the route the walk already
    // knows, so every stop after this one reads the same screen it always did.
    touch(490, 240); pump(3); release(); pump(45);   // Wallet tile -> KEYS
    touch(400, 150); pump(3); release(); pump(6);    // PAIRING -> PAIR COORDINATOR
    tap_str(STR_R_NEXT, 3, 6);                       // NEXT -> HOW TO PAIR
  }
  tap_str(STR_C_BACK, 3, 6);     // BACK -> the QR page
  // BACK lands on the tab it left, which is what the context remembers for.
  tap_str(STR_C_BACK, 3, 6);     // BACK -> KEYS, still on COORDINATOR
  touch(400, 215); pump(3); release(); pump(6);     // SILENT PAYMENT -> consent warning
  save("/tmp/sim_sp_warn.ppm");
  tap_str(STR_W_HOLD_SHOW, 25, 6);    // a press with no travel: key stays hidden
    save("/tmp/sim_sp_warn_early.ppm"); // key stays hidden; warning unchanged
  // The failure branch first, because it is one hold away and nothing else in
  // the walk can reach it: kiss_info.c only draws the QR when the export
  // succeeds, so a derivation that fails renders a different screen that had
  // never been photographed in any locale.
  s_sim_sp_export_fail = 1;
  slide_fire(STR_W_HOLD_SHOW);      // the full slide -> export refuses
  save("/tmp/sim_sp_key_fail.ppm");                 // no QR: the refusal render
  s_sim_sp_export_fail = 0;
  // DONE, not BACK: the refusal render carries the same exit the success one
  // does. Then take the row again for the working export below.
  tap_str(STR_C_DONE, 3, 6);     // DONE -> WALLET
  touch(400, 215); pump(3); release(); pump(6);     // SILENT PAYMENT -> consent
  slide_fire(STR_W_HOLD_SHOW);      // the full slide -> export
  save("/tmp/sim_sp_key.ppm");
  touch(198, 228); pump(3); release(); pump(6);     // private scan-key QR -> zoom
  save("/tmp/sim_sp_key_zoom.ppm");
  touch(763, 35); pump(3); release(); pump(6);      // close zoom
  tap_str(STR_C_DONE, 3, 6);     // DONE -> WALLET screen
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home
  // Two presses at (680, 430) used to follow, written as BACK for a layout
  // two redesigns ago. The page was already home, so they landed on nothing --
  // until the theme tag became a control in that corner, and then they
  // stepped the theme twice and every frame after this one was drawn in pink.
  // So this stop says what it expects: the walk is dressed as it began, in
  // MONO or in the theme SIM_ACCENT picked.
  if (wt_accent_get() != g_walk_accent) {
    printf("FAIL: home/end: the theme is %s, so a walk tap stepped it\n",
           wt_accent_name());
    g_walk_fails++;
  }
  save("/tmp/sim_home_end.ppm");
  kiss_usage_wipe();             // the coordinator's word was the walk's, not the owner's

  // step 5: Sign via SD — the tabbed page, file list, verify, hold, signed
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> SIGN page
  save("/tmp/sim_sign_choose.ppm");                 // SCAN QR tab, the airgap
  must_show("sign page, scan tab", tr(STR_S_POINT_CAM));
  // The [ ? ] tab. The explainer swaps the lane, so the way back is the mark
  // itself -- or the selected tab, both walked here.
  touch(720, 85); pump(3); release(); pump(45);     // [ ? ] -> signing explainer; 45 lands the stagger
  save("/tmp/sim_sign_help.ppm");
  must_show("sign [ ? ]", tr(STR_S_HELP_HEAD));
  touch(720, 85); pump(3); release(); pump(45);     // [ ? ] again -> the tab; 45 outlasts the exit stagger
  must_show("sign [ ? ] closed", tr(STR_S_POINT_CAM));
  // The page's open flipped the first-run flag for the whole device; put it
  // back so the downstream KEYS stop stays the canonical first-run frame.
  wt_help_seen_set(false);
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab -> the list
  save("/tmp/sim_sign_files.ppm");
  // SWIPED, with a finger: the eight file fixture overflows one page of
  // three, and a horizontal stroke is now the ONLY way between pages, so the
  // walk's swipe is the regression test for the gesture wiring itself. The
  // stroke deliberately STARTS ON A ROW: crossing the 50px gesture limit has
  // to flip the page and must NOT also open the file the finger touched
  // first -- the frames differing (check_sim_taps.py) and the page-2 needle
  // prove the flip, and landing on a list rather than a verify screen proves
  // the click was swallowed.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(30);                              // swipe left -> page 2
  save("/tmp/sim_sign_files_p2.ppm");               // rows the fold used to hide
  must_show("file list page 2", "warn-COMBO.psbt");
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(30);                              // swipe right -> page 1
  must_show("file list page 1", "payment-01.psbt");
  // Page 1 is the deck's left edge inside this tab: one more stroke right
  // crosses the tab boundary onto SCAN QR, and the tab strip follows.
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(40);
  must_show("sign/deck crossed to scan tab", tr(STR_S_POINT_CAM));
  tap_str(STR_S_FROM_SD, 3, 30);      // back in by the strip, page 1 fresh
  must_show("sign/deck return to list", "payment-01.psbt");
  // Row press feedback (wt_line_press). The device has no haptics, so a
  // press is answered optically or not at all, and "not at all" is the kind
  // of thing a refactor takes away in silence. This is the walk's ordinary
  // first-file tap, photographed twice on the way through: the pressed rail
  // exists ONLY while the finger is down, so if it stops rendering the two
  // frames become identical and check_sim_taps.py fails.
  // 19 pumps held is ~304ms, deliberately under LVGL's 400ms long-press.
  touch(328, 150); pump(5);                        // first file, held
  save("/tmp/sim_sign_row_pressed.ppm");           // press answered
  pump(14);
  save("/tmp/sim_sign_row_held.ppm");              // still held, settled
  release(); pump(8);                              // -> verify (READY)
  save("/tmp/sim_sign_verify.ppm");                 // FOLDED address + SHOW FULL
  // The fold, opened and closed. Both states are a screen an owner signs from,
  // so both have to be photographed in all 21 locales -- the folded one is a
  // mono23 line a longer testnet prefix can push at the panel edge, and the
  // full one is the render that used to be the only one there was.
  //
  // The total is the unit switch. Tap it, and every amount on the screen --
  // the big total, the pair under it, and every strand label on the graph --
  // has to move to BTC together; tap it back and the frame must be the one
  // photographed before. A wallet that shows two units and switches only some
  // of them is worse than one that shows a single unit.
  touch(120, 130); pump(3); release(); pump(10);
  save("/tmp/sim_sign_btc.ppm");            // the same transaction, in BTC
  must_show("btc unit", "BTC");
  must_show("btc unit", "0.00060000");   // the hero is what the recipient gets
  // A STRAND label, not the total: every figure on the device is the switch,
  // so the one at the end of the recipient strand has to work too.
#if KISS_NARROW
  // BY THE FIGURE on the 3.5in. The output column's x follows its widest row
  // there (wt_bundle), so a locale with a long change label -- WECHSELGELD
  // (MEINS) -- starts the column left of English's and this x landed on the
  // mark beside the amount instead. The strand's figure is built after the
  // hero's, so it is the last label reading it.
  tap_label_last("0.00060000", 10);
#else
  touch(505, 185); pump(3); release(); pump(10);
#endif
  must_show("sats unit", "60 000");

  // NO COINS "?" any more. It defined "input" -- a glossary term, and the
  // glossary is one tap behind DETAILS with the other seven. Three "?" in the
  // content of the screen that matters most is what the bench was reading as
  // overwhelming.

  // No tap and no second frame: the whole address is on the glass from the
  // moment the screen builds. It used to arrive folded to eight characters
  // behind a control called FULL ADDRESS, so what an owner compared depended
  // on whether they found a toggle that read like a heading.
  //
  // The verify screen shows the FOLD, the same one RECEIVE draws: prefix, the
  // four after it, an ellipsis, then the last twelve in three blocks with the
  // final eight lit. The needle is the WHOLE fold, spans joined, so it pins
  // which characters are dropped and not merely that something was. The WHOLE address is one tap
  // away on the card below, and that card is where the full grouped form is
  // asserted -- so the two needles together pin both renderings and which
  // screen each belongs to.
  must_show("verify/address", ADDR_FOLD("bc1qcr", "8te4", "80jy", "8z30 6fyu"));
  // The output ROW is the control now, at every recipient count -- the card
  // below the graph is gone and every destination rides its own strand. The
  // first output row sits at the top of the graph's output lane, which starts
  // at x = 24 + BL_X and runs to the margin. Tapping it opens the same card
  // the card used to: this destination across the whole lane, where a careful
  // comparison happens and a 117 character silent payment has room to be one.
  // The ADDRESS LINE of the recipient row, not its amount: the amount is the
  // unit switch on every screen of this device, so the two lines of a row are
  // two controls and each is the thing under the finger.
  // BY NAME, not by coordinate. The address line moves whenever the graph band
  // does, and a tap that lands on empty glass does not fail here -- it fails
  // two screens later, as a segfault in whatever the miss eventually reaches.
  if (!tap_lit("8z30 6fyu", 3, 8)) {
    printf("FAIL: the recipient's address line was not tappable\n");
    return 1;
  }
  save("/tmp/sim_sign_addr_mid.ppm");
  pump(30);                                          // let the stagger settle
  save("/tmp/sim_sign_addr.ppm");
  must_show("address card/title", tr(STR_R_VT));
  must_show("address card/addr", "bc1qcr 8te4 kr60 9gca wutm rza0 j4xv 80jy 8z30 6fyu");   // every character, on the card
  must_show("address card/cmp", tr(STR_S_CMP_8));
  tap_str(STR_C_OK, 3, 8);     // OK closes the card

  // NO RBF CHIP AND NO META ROW on this screen. The pair below the graph read
  // "TESTNET, practice coins  ·  REPLACEABL..." -- ellipsised in English at
  // HEAD -- and carried a third "?" of its own. RBF is a flag row on
  // DETAILS > TRANSACTION with the same card behind it, which the deck leg
  // below already walks; the network is a badge on the hero row now, beside
  // the amount whose meaning it changes.

  tap_str(STR_S_DETAILS, 3, 30);    // DETAILS -> the deck, INPUTS tab
  save("/tmp/sim_sign_details.ppm");
  // The stroke crosses the deck STARTING OVER THE LIST: the inputs list is a
  // vertical scroller, and a scroller that ate horizontal strokes would kill
  // the swipe exactly where a finger actually lands on this page.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  if (!find_click_addr(lv_screen_active(), "bc1q")) {
    printf("FAIL: details/swipe over the inputs list did not reach OUTPUTS\n");
    g_walk_fails++;
  }
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);                              // and back to INPUTS
  // The corner [ ? ] opens TERMS -- three definition rows, not eight cells of
  // reference. A page, so it leaves by BACK and lands back on the deck, on
  // the tab it left.
  touch(720, 85); pump(3); release(); pump(30);
  save("/tmp/sim_sign_glossary.ppm");
  must_show("sign/terms", tr(STR_T_PSBT_CAP));
  // Row 1 OPEN. n=3 is a 94px closed row from WT_LANE_Y, so THE FEE centres
  // on 255 -- and the open state is the only one that shows a definition and
  // its TECHNICAL line at all.
  touch(400, 255); pump(3); release(); pump(30);
  save("/tmp/sim_sign_terms_open.ppm");
  must_show("sign/terms open", tr(STR_T_FEE_TERM));
  // PAGE TWO. THE FEE is the one term with arithmetic behind it, so its open
  // row puts MORE in the band's left lane -- the same lane that carried the
  // hint a moment ago, because a lane holding two lines holds none.
  tap_str(STR_H_MORE, 3, 20);
  save("/tmp/sim_sign_fee2.ppm");                   // size x rate = the fee
  must_show("sign/fee page two", tr(STR_T_FEE2_C3));
  tap_str(STR_C_BACK, 3, 20);                       // BACK -> the term list
  tap_str(STR_C_BACK, 3, 30);    // BACK -> DETAILS, INPUTS again
  // ...and the tab counts DOWN. Leaving with a row open is finishing with
  // it, so THE FEE is read now and the mark reads [ ? 2 ]. This is the whole
  // point of the count: a page that says how much of itself is still new.
  save("/tmp/sim_sign_terms_counted.ppm");
  if (kiss_terms_unread(KISS_TERMS_SIGN, 3) != 2) {
    printf("FAIL: reading a term did not count down: %d unread\n",
           kiss_terms_unread(KISS_TERMS_SIGN, 3));
    return 1;
  }
  // OUTPUTS: an output ROW opens the whole address. The fold drops the middle
  // of a destination somebody else chose, and the characters it drops have to
  // stay reachable from where they were dropped -- two taps from the graph to
  // every character of any output, change included.
  tap_str(STR_S_D_TAB_OUTS, 3, 50);
  save("/tmp/sim_sign_details_outs.ppm");
  {
    lv_obj_t *ao = find_click_addr(lv_screen_active(), "bc1q");
    if (!ao) {
      printf("FAIL: details row: no pressable folded address on the page\n");
      g_walk_fails++;
    } else {
      lv_area_t a;
      lv_obj_get_coords(ao, &a);
      touch_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2); pump(3); release(); pump(30);
    }
  }
  save("/tmp/sim_sign_details_addr.ppm");
  // The WHOLE grouped address, not the "bc1qcr 8te4" prefix the fold shares with
  // it: that prefix is on the OUTPUTS tab too, so it would pass with the card
  // never opened at all.
  must_show("details row/full addr",
            "bc1qcr 8te4 kr60 9gca wutm rza0 j4xv 80jy 8z30 6fyu");
  must_show("details row/cmp", tr(STR_S_CMP_8));
  tap_str(STR_C_OK, 3, 8);            // OK closes the card, OUTPUTS stays up
  // TRANSACTION: the facts strip, each with its own "?". The chips are found
  // by mark and order below the strip -- txid, fee, locktime, sighash, rbf.
  tap_str(STR_S_D_TAB_TX, 3, 50);
  save("/tmp/sim_sign_details_tx.ppm");
  {
    lv_obj_t *chip = det_chip(3);              // SIGHASH, the least-known term
    if (chip) {
      lv_obj_t *par = lv_obj_get_parent(chip);
      touch_at(lv_obj_get_x(par) + SX(15), lv_obj_get_y(par) + SY(15));
      pump(3); release(); pump(30);
    }
  }
  save("/tmp/sim_sign_term_sighash.ppm");
  tap_str(STR_C_OK, 3, 6);     // OK closes the card
  // The TXID card: it says what an owner actually wants an id FOR, so it
  // needs a stop or no gate sees the copy at all.
  {
    lv_obj_t *chip = det_chip(0);            // TXID heads the strip
    if (chip) {
      lv_obj_t *par = lv_obj_get_parent(chip);
      touch_at(lv_obj_get_x(par) + SX(15), lv_obj_get_y(par) + SY(15));
      pump(3); release(); pump(40);   // 40: wt_card_intro staggers the overlay over 40+300ms and each child
      // takes 220 to settle, so the LAST one is still travelling 560ms in,
      // against 480ms of pump. The card was always photographed mid intro.
    } else {
      printf("FAIL: details/txid: no term chip heading the strip\n");
      g_walk_fails++;
    }
  }
  save("/tmp/sim_sign_term_txid.ppm");
  // NOT the heading: S_D_TXID is printed on the page underneath too, so that
  // needle passes whichever card is open. The body exists only on the card.
  must_show("details/txid", tr(STR_S_D_TXID_SAME));
  must_show_exact("details/txid abbreviation keeps the final eight digits",
                  "9f86d081\xE2\x80\xA6" "b0f00a08");
  tap_str(STR_C_OK, 3, 6);     // OK closes the card
  // And the stroke: past TRANSACTION opens the explainers, a right stroke on
  // them lands back on the tab it left -- the deck promise, kept here too.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  // By a TERM and not by the title: the page is called TERMS now and so is
  // the trail segment every [ ? ] lane wears, so the title alone would pass
  // on any of them.
  must_show("details/swipe past tx opens explainers", tr(STR_T_PSBT_CAP));
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("details/swipe back to transaction", tr(STR_S_D_TXID));
  tap_str(STR_C_BACK, 3, 6);     // BACK -> verify again
  // The accent changed while this screen was UP, which is the case the flags
  // exist for and the one no rebuild can cover: every other check in this walk
  // runs a whole locale or a whole accent from scratch, so a builder that gets
  // the colour right and a restyle that never repaints look identical.
  //
  // Three channels, three ways of failing silently. The rim is a border, the
  // strand is a line and the sweep is a fill, and a flag that only ever set a
  // text colour did nothing to any of them while appearing correctly set.
  //
  // The third channel used to be named as the hold ring, and was never checked
  // -- it could not be. That ring was built inside an opaque pill created after
  // it and had not drawn a pixel since the day it was added, so an assertion
  // here would have been reading the style of something nobody could see. The
  // sweep is on the glass, so this is the first time the comment's third
  // channel and the code's third channel are the same object.
  {
    lv_obj_t *hp = act_for(STR_S_HOLD_TO_SIGN, "accent restyle");
    lv_obj_t *ln = find_accent_line(lv_screen_active());
    if (!ln) {
      printf("FAIL: no accent-flagged strand on the verify screen\n");
      return 1;
    }
    if (hp) {
      // By its flag, not its index: the sweep is moved behind the label after
      // it is built, so which child it is depends on an ordering this check
      // has no business knowing.
      lv_obj_t *sw = NULL;
      for (uint32_t ci = 0; ci < lv_obj_get_child_count(hp); ci++) {
        lv_obj_t *c = lv_obj_get_child(hp, ci);
        if (lv_obj_has_flag(c, WT_FLAG_ACCENT_FILL)) { sw = c; break; }
      }
      if (!sw) {
        printf("FAIL: no accent-flagged sweep under HOLD TO SIGN\n");
        return 1;
      }
      // The rim went with the box: the slide is a bar and a knob now, so the
      // accent-following surfaces are the WORD (WT_FLAG_ACCENT) and the
      // knob/fill (WT_FLAG_ACCENT_FILL). Same three channels, new carriers.
      lv_obj_t *wd = NULL;
      for (uint32_t ci = 0; ci < lv_obj_get_child_count(hp); ci++) {
        lv_obj_t *c = lv_obj_get_child(hp, ci);
        if (lv_obj_has_flag(c, WT_FLAG_ACCENT)) { wd = c; break; }
      }
      if (!wd) {
        printf("FAIL: no accent-flagged word on the slide to sign\n");
        return 1;
      }
      const int was = wt_accent_get();
      lv_color_t b0 = lv_obj_get_style_text_color(wd, LV_PART_MAIN);
      lv_color_t l0 = lv_obj_get_style_line_color(ln, LV_PART_MAIN);
      lv_color_t f0 = lv_obj_get_style_bg_color(sw, LV_PART_MAIN);
      wt_accent_set(was == WT_ACC_GREEN ? WT_ACC_ORANGE : WT_ACC_GREEN);
      wt_accent_restyle(lv_screen_active());
      pump(2);
      lv_color_t b1 = lv_obj_get_style_text_color(wd, LV_PART_MAIN);
      if (lv_color_eq(b0, b1)) {
        printf("FAIL: SLIDE TO SIGN kept its old ink through an accent change\n");
        return 1;
      }
      if (!lv_color_eq(b1, wt_accent())) {
        printf("FAIL: SLIDE TO SIGN's word is not the accent after a restyle\n");
        return 1;
      }
      lv_color_t l1 = lv_obj_get_style_line_color(ln, LV_PART_MAIN);
      if (lv_color_eq(l0, l1) || !lv_color_eq(l1, wt_accent())) {
        printf("FAIL: the change strand kept its old accent through a change\n");
        return 1;
      }
      lv_color_t f1 = lv_obj_get_style_bg_color(sw, LV_PART_MAIN);
      if (lv_color_eq(f0, f1) || !lv_color_eq(f1, wt_accent())) {
        printf("FAIL: the hold sweep kept its old accent through a change\n");
        return 1;
      }
      save("/tmp/sim_sign_accent.ppm");
      wt_accent_set(was);
      wt_accent_restyle(lv_screen_active());
      pump(2);
      printf("ok: rim, strand and sweep follow the accent with no rebuild\n");
    }
  }

  // The slide, sampled three times across the track. One frame cannot show
  // a fill: it looks exactly like a strand that is simply that long. Three
  // at 25, 50 and 75 percent of the 310 travel are what make the length a
  // function of the finger, and a fill wired to anything else -- a coin
  // index, a signing estimate -- lands the same in all three.
  // Travel is the track minus the 44px knob -- 266 of 310 -- and the drags
  // below are quarters of THAT, plus the 8px deadband the knob does not move
  // through. 75% is 208 and the snap is at 85%, so the third stop is a frame
  // the gesture is still holding rather than one it has already finished.
  slide_grip(STR_S_HOLD_TO_SIGN); slide_go(74);
  save("/tmp/sim_sign_hold_q.ppm");
  slide_go(141);                                    // sweep ~half across
  save("/tmp/sim_sign_hold.ppm");
  slide_go(208);
  save("/tmp/sim_sign_hold_3q.ppm");
  if (!kiss_sign_test_locked()) {
    printf("FAIL: the output side never stood down for the hold\n");
    return 1;
  }

  // Let go early -- and NOTHING happens for 800ms. The travel is banked, the
  // strands stay forward, the padlock stays, and the label offers to carry on.
  // A lift is not a decision any more, and this is the frame that says so.
  release(); pump(8);
  save("/tmp/sim_sign_paused.ppm");
  if (!kiss_sign_test_locked()) {
    printf("FAIL: the pause window let the output side back up\n");
    return 1;
  }

  // Past the window, and past the 200ms the fill takes to run home after it:
  // 70 frames is 1120ms against 1000, and the release itself is not seen until
  // the indev's next read. 56 was 896 and sat inside the window.
  pump(70);
  save("/tmp/sim_sign_abandon.ppm");
  if (kiss_sign_test_locked()) {
    printf("FAIL: an abandoned hold left the output side locked down\n");
    return 1;
  }

  slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);    // past the track: signs
  release(); pump(64);                              // past REVEAL_TRAVEL_MS
  // The reveal, and the reason the walk stops here rather than landing straight
  // on the exit screen. The graph has spent the whole flow claiming a strand in
  // the accent means a signature exists; this is the frame where that is
  // discharged, all inputs together, because one libwally call signed all of
  // them and there was never a per coin moment to show.
  //
  // 64 frames, not 8: the strands CROSS to the accent over REVEAL_TRAVEL_MS
  // now rather than switching between two frames, so 8 caught them a third of
  // the way over and the frame this stop exists for was a colour that means
  // nothing. REVEAL_TRAVEL_MS is 900 and the harness runs 16ms frames, so the
  // crossing is 57 of them and 64 clears it. It was 40 while the travel was
  // 520; the pair moves together or this stop photographs a half-signed graph.
  save("/tmp/sim_sign_reveal.ppm");
  // 110, not 50: REVEAL_MS went 700 -> 1600 so the answer is on the glass long
  // enough to read. 1600ms is 100 frames. Landing short here does not fail
  // here -- it fails four screens later on a DONE action that is not up yet, and
  // then cascades through every BACK after it.
  // 152, not 110. The first 36 clear REVEAL_MS (1600ms, 100 frames) and write
  // the card; the rest are the motion's own, and they are counted so that this
  // stop lands 1856ms into it. That is the one moment the whole overlay is on
  // the glass at once: the block settled at 600, the status line flipped green
  // at 850, the last character of the code locked at 1660 and the sentence all
  // the way up at 1800, with the handover at 2200 still ahead. 110 landed at
  // 1184 -- mid code, before the sentence exists -- so the two lines this
  // motion was rebuilt around were in no frame any gate ever looked at.
  pump(152);                                        // past REVEAL_MS: writes SD
  // The arrival motion, drawn OVER the finished exit screen.
  save("/tmp/sim_sign_arrival.ppm");
  // Any press ends it. Photographed straight after, because the whole point
  // of the rule is that a filename an owner is reading back must never be mid
  // scramble -- if the skip did not land, this frame says so.
  touch(400, 240); pump(3); release(); pump(20);
  save("/tmp/sim_sign_done.ppm");
  // The destination line, which is a CONTROL and had never been pressed.
  // Tapped by its own object rather than by coordinate: the address is placed
  // on a width the locale's font decides, so a fixed x would prove only the
  // English screen. The press lands 12px BELOW the object's own bottom edge --
  // inside the widened click area and outside the glyphs -- because a target
  // only a dead-centre tap can hit is what shipped, and what a finger missed.
  {
    lv_obj_t *ad = find_span_click(lv_screen_active());
    if (!ad) {
      printf("FAIL: the signed receipt has no tappable destination\n");
      g_walk_fails++;
    } else {
      lv_area_t a; lv_obj_get_coords(ad, &a);
      const int before = g_walk_fails;
      // A literal 12, not SY(12): the widened area it probes is a literal 16
      // (kiss_sign.c sets it in pixels, a finger pad like the other click
      // pads), so the probe is in pixels too. Scaled, it reached 18 on the 5in
      // and landed outside the pad, failing the stop on a target that works.
      touch_at((a.x1 + a.x2) / 2, a.y2 + 12); pump(3); release(); pump(12);
      // STR_R_VT, the card's title, and not the lesson body: ADDR_HELP_B is
      // two sentences with a newline between them and must_show matches a
      // needle against one label's whole text, so the body can never match.
      must_show("receipt address opens", tr(STR_R_VT));
      tap_str(STR_C_OK, 3, 8);                      // close -> the same receipt
      // Guarded, because an unconditional ok: printed itself beside its own
      // FAIL the first time this ran against the narrow target, which is a
      // walk telling a reader two opposite things about one stop.
      if (g_walk_fails == before)
        printf("ok: the receipt's address opens under a press off the glyphs\n");
    }
  }
  // By the glyph, not by pixel. The chip is right aligned against the artifact
  // card's edge now, so its x is whatever the code's width leaves -- a number
  // that changes with the font the locale picked. The failure mode of getting
  // this wrong is the quiet one: the tap misses, every later save() photographs
  // the screen it was already on, and the sweep comes back clean.
  //
  // The code is on the screen AND in the panel now. The panel keeps it because
  // it is where the comparison is taught; the next frame must show it above
  // the two example rows.
  tap_label_exact("?");                             // ? beside SIGNATURE -> panel
  save("/tmp/sim_sign_sigcheck.ppm");
  tap_str(STR_C_BACK, 3, 6);     // BACK -> signed screen again
  tap_str(STR_C_DONE, 3, 6);     // DONE -> home
  touch(130, 240); pump(3); release(); pump(6);     // Sign again -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab -> the list
  touch(328, 216); pump(3); release(); pump(8);     // the STOP file -> blocked verify
  save("/tmp/sim_sign_stop.ppm");
  // BACK is ONE STEP now: from a transaction it returns to the list that
  // transaction came from, not to the home screen. The three files below are
  // opened one after another without ever leaving SIGN, which is the whole
  // point -- picking the wrong file used to cost the entire trip back in.
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> the file list
  save("/tmp/sim_sign_back_files.ppm");
  // payment-01.psbt was signed a few taps ago, so its row must now read SIGNED
  // ALREADY in amber and REMOVE SIGNED must have appeared in the action row.
  // That is the whole bug: the badge used to be computed from the row's OWN
  // name, so the source stayed grey UNSIGNED with its signature sitting right
  // beneath it, and there was no way to see what had already been done.
  // tr(), not the English: this walk runs in all 21 locales.
  must_show("file list after signing", tr(STR_S_SIGNED_ALREADY));
  must_show("file list after signing", tr(STR_S_RM_SIGNED));
  // A destination these keys have paid before, on the plain single-recipient
  // screen and nowhere else: the difference is one chip beside the caption and
  // a third entry on the card behind it. Small differences are exactly what a
  // rendered frame is for -- whether the chip fits the caption row without
  // pushing the network and RBF pair off the end, and whether the card still
  // holds three entries, are not questions a gate can ask.
  //
  // Driven by the stub flag rather than by a fixture of its own. An eighth file
  // on the fake SD moves the "showing 4 of N" line and every row tap below it.
  s_sim_payee_known = true;
  if (tap_row_prefix("payment-01")) {
    save("/tmp/sim_sign_known.ppm");
    // NOT the words: the caption row that carried them is gone with the
    // address card, and a destination these keys have paid before wears a bare
    // MARK on its strand instead -- kiss_payee.h's own rule, recognition only.
    // The words are on the card this row opens, which is asserted below.
    //
    // ...and the address is still whole and unmoved. The mark is an addition
    // to the row, never a claim that takes the destination's place.
    must_show("paid before (address)",
              ADDR_FOLD("bc1qcr", "8te4", "80jy", "8z30 6fyu"));
    // The recipient ROW, which is the control an owner presses now: one
    // layout at every count, and the card that used to be here is gone.
    // By name, for the reason the first address tap gives above.
    if (!tap_lit("8z30 6fyu", 3, 30)) {
      printf("FAIL: the paid-before address line was not tappable\n");
      return 1;
    }
    save("/tmp/sim_sign_known_why.ppm");
    // The BODY, not the whole string: WT_GRID_ICONS splits each entry at its
    // "HEAD: " and puts the two halves in separate labels, so the full string
    // is never one label's text. Same split in every locale, so this stays
    // locale independent.
    {
      // Split by the SAME function the screen splits with, not by a strstr
      // for ": ". Chinese writes a FULLWIDTH COLON, U+FF1A, and puts no space
      // after it, so the ASCII search found nothing, fell back to asserting
      // the WHOLE string, and could never match: the two halves are in
      // separate labels by construction. wt_split_colon already knows about
      // U+FF1A -- kiss_theme.c handles both -- so the screen was right and
      // only this line was guessing at what it had done.
      char head[128];
      const char *b = wt_split_colon(tr(STR_S_PAYEE_HELP), head, sizeof head);
      must_show("paid before, why", b ? b : tr(STR_S_PAYEE_HELP));
    }
    tap_str(STR_C_OK, 3, 6);
    tap_str(STR_C_BACK, 3, 6);   // BACK -> the file list
  }
  s_sim_payee_known = false;
  // REMOVE SIGNED is at 48..388 x 404..456; this is its centre.
  tap_str(STR_S_RM_SIGNED, 3, 8);
  save("/tmp/sim_sign_rm_list.ppm");                // one row per signed file
  // Row 0's own slide rule: rows start at y=114, 76 tall, control at local
  // (520,18) 170x40, so 568..738 x 132..172. A tap is NOT enough.
  touch(652, 164); pump(2); release(); pump(4);
  save("/tmp/sim_sign_rm_noop.ppm");                // still the list, nothing gone
  slide_at(652, 164, 85);                           // half the 170: partial red fill
  lv_refr_now(NULL);
  save("/tmp/sim_sign_rm_holding.ppm");
  release(); pump(6);                               // let go early -> nothing happened
  save("/tmp/sim_sign_rm_letgo.ppm");               // still the list, unchanged
  tap_str(STR_C_BACK, 3, 8);     // BACK, keep the fixtures
  save("/tmp/sim_sign_rm_back.ppm");                // back to the file list
  touch(328, 282); pump(3); release(); pump(8);     // the FEE file -> amber caution
  save("/tmp/sim_sign_fee.ppm");                    // summary + "I UNDERSTAND" gate
  // I UNDERSTAND moved out of the action row and into the caution row itself,
  // which is the point of the redraw: the answer sits beside the thing being
  // read, and HOLD TO SIGN keeps its coordinates in both states. The action is
  // local (543,8) 170x40 inside a row pinned at (24, SG_PANEL_Y), so row 0's is
  // 567..737 x 158..198. This is its centre. It was still tapping the old
  // action-row position at (364,430), which the redraw deleted.
  // The bar dropped to y=344 under the bundle graph, and its action went with it:
  // bar-relative (543,2) 170x40 is now 567..737 x 346..386. This is its centre.
  // The caution SENTENCE is a link into the word it is about: a high fee
  // lands on THE FEE, already open. wt_note_fit sizes the label to its TEXT,
  // so the target is the words themselves at x=110 -- not the lane they sit
  // in -- and well clear of the ack control at 652.
  touch(110, 312); pump(3); release(); pump(30);
  save("/tmp/sim_sign_caution_term.ppm");           // THE FEE, open on arrival
  must_show("sign/caution links to its term", tr(STR_T_FEE_TERM));
  tap_str(STR_C_BACK, 3, 30);                       // BACK -> the verify screen
  // 312, not 366: the caution bar moved up to 290..334 when the slide grew
  // the action band to 344. All three taps on it are this same centre.
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 6);         // I UNDERSTAND -> row goes green
  save("/tmp/sim_sign_fee_ack.ppm");
  // BACK out of a screen an acknowledgement repainted. The tap above is what
  // makes the orphaned-screen check at the end of this walk mean anything: the
  // repaint is the only thing in the app that ever replaced a live screen
  // without deleting it, so if the ack action is not actually hit, nothing counts
  // an orphan and the check passes on a build that leaks.
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> the file list
  // A file this device cannot read. It is the only sign screen nothing had ever
  // photographed, and it is the one a new owner is most likely to meet: a wrong
  // export or a truncated write produces exactly this, so it has to say where
  // to put a good file.
  //
  // It sorts LAST on the card, so reaching it is swipe-until-found rather than
  // a coordinate -- and the pages are COUNTED on the way out so the same number
  // comes back. Every stop below this one taps a row by POSITION, and a list
  // left on page four makes those stops report findings about whatever happens
  // to be under the finger. The assertion after the walk back is what turns a
  // miscount into a failure HERE rather than three screens later.
  {
    int fwd = 0;
    bool got = false;
    for (; fwd < 6 && !got; ) {
      got = tap_lit("GARBLE", 3, 12);
      if (got) break;
      for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
      release(); pump(30);
      fwd++;
    }
    if (!got) { printf("FAIL: the unreadable file was never reachable\n"); return 1; }
    save("/tmp/sim_sign_not_psbt.ppm");
    must_show("unreadable file names the fix", tr(STR_S_FIX_SD));
    tap_str(STR_C_BACK, 3, 6);                      // -> the list, page `fwd`
    for (int pg = 0; pg < fwd; pg++) {
      for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
      release(); pump(30);
    }
    must_show("file list back on page one", "payment-01");
  }
  // The refusal with nothing to DO about it. Every stop above this one carries
  // an instruction from stop_body, so the branch the OTHER thirty reasons take
  // -- verdict, then the two facts that are true of all of them -- had never
  // been rendered by anything. Same swipe-until-found and same page count-back
  // as GARBLE above, for the same reason: the stops below tap by position.
  {
    int fwd = 0;
    bool got = false;
    for (; fwd < 6 && !got; ) {
      got = tap_lit("SIGHASH", 3, 12);
      if (got) break;
      for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
      release(); pump(30);
      fwd++;
    }
    if (!got) { printf("FAIL: the bodyless refusal was never reachable\n"); return 1; }
    save("/tmp/sim_sign_stop_plain.ppm");
    must_show("refusal with no remedy says nothing was signed",
              tr(STR_S_STOP_NOSIG));
    must_show("refusal with no remedy names the coordinator",
              tr(STR_S_STOP_REDO));
    tap_str(STR_C_BACK, 3, 6);                      // -> the list, page `fwd`
    for (int pg = 0; pg < fwd; pg++) {
      for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
      release(); pump(30);
    }
    must_show("file list back on page one again", "payment-01");
  }
  // warn-COMBO leads page two now: ten files, three a page.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(30);                              // swipe left -> page 2
  touch(328, 150); pump(3); release(); pump(8);     // COMBO file -> stacked cautions
  save("/tmp/sim_sign_combo.ppm");
  // THE regression. Five cautions used to replace the output panels outright,
  // so the destination vanished from the transactions the device trusted least
  // -- and a coordinator could induce exactly that by padding the input count
  // or leaving the previous transactions off. The frame above proves it looks
  // right; these three prove the facts are actually on it.
  //
  // Two assertions where there was one, because the address is FOLDED now and
  // the guarantee has two halves: something address shaped is on the glass
  // without a tap, and the whole of it is one tap away. Checking only the
  // second would pass on a screen that folded the address to nothing.
  //
  // The amounts lost their " sats" when they became strand labels: the unit is
  // stated once, on the hero, and repeating it on every row of a graph whose
  // rows are all the same unit is the restatement the copy rules cut. The
  // guarantee is unchanged -- these two numbers are on the glass without a tap.
  must_show("verify (5 cautions)", "bc1q");           // folded, prefix span
  // The fee is on the first page; the change is not. A cautioned screen has a
  // shorter band and the rows are taller than they were, so this transaction
  // pages -- and the read-to-the-end gate is what guarantees the change row
  // reaches the glass, which is a stronger promise than "it is on the first
  // screenful". The end of the list is walked below.
  must_show("verify (5 cautions)", "800");            // the fee
  must_show("verify (5 cautions, address)",
            ADDR_FOLD("bc1qcr", "8te4", "80jy", "8z30 6fyu"));
  // The input TOTAL, and it is a control. Above one coin the graph draws a
  // breakdown, so the sum goes on the caption line: 4 000 in, against 3 000 and
  // 800 and 200 out, is the only arithmetic that says whether the fee is the
  // fee, and it used to be a DETAILS tap away on the one screen that exists to
  // catch a transaction lying about itself. Tapped, it flips the unit like
  // every other figure on the device -- which is also what proves it landed
  // somewhere a finger reaches, since its x comes off the caption's rendered
  // width and the chip past it rather than a number written here.
  must_show("verify (5 cautions)", "4 000");
  tap_label_exact("4 000");
  must_show("input total is the unit switch", "0.00004000");
  tap_label_exact("0.00004000");
  must_show("input total switches back", "4 000");
  // Five cautions and the recipient address on the SAME screen. This frame is
  // the regression: the address panel used to be replaced by the row stack, so
  // the transaction the device trusted least was the one whose destination it
  // never showed. The bar action keeps the row action's x, so the FEE ack tap above
  // and this REVIEW tap land in the same place.
  // BY ITS WORDS, not by an x. The action sits at the right of the caution
  // bar and its left edge comes off the rendered width of its own label, so a
  // hard coded 652 lands on REVIEW in English and past the end of the shorter
  // word in most other locales -- the walk then tapped the bar itself, stayed
  // on verify, and every later stop in the sign flow photographed the wrong
  // screen. Nothing said so: the taps after it all hit something.
  tap_str(STR_S_C_REVIEW, 3, 8);                    // REVIEW -> the rows, own page
  save("/tmp/sim_sign_cautions.ppm");
  // Row 0's I UNDERSTAND: rows start at y=88 with the action at local (543,8),
  // so it is 567..737 x 96..136. This is its centre.
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 8);         // row 0 -> green, page repaints
  save("/tmp/sim_sign_cautions_ack.ppm");
  tap_str(STR_C_BACK, 3, 8);     // BACK -> verify, address still there
  save("/tmp/sim_sign_combo_back.ppm");
  // The caution "?" used to be anchored to the top of the caution stack, so
  // its y moved with the number of cautions that fired. The bar is one row at
  // one y whatever the count, so the chip at (738,108) never moves. This is its
  // centre.
  // pump(6) caught this card mid fade, so the frame showed a dimmed screen and
  // an icon on its way in. The card is the only place the caution reasons are
  // spelled out, and with four of them stacked it is exactly the frame worth
  // looking at, so wait for the fade to finish before saving.
  touch(753, 123); pump(3); release(); pump(30);    // "?" -> WHY FLAGGED card
  save("/tmp/sim_sign_why.ppm");
  tap_str(STR_C_OK, 3, 6);     // OK closes the card
#if KISS_NARROW
  // The 3.5in deals five cautions onto stacked cards, and each OK uncovers the
  // next one; BACK below is only reachable once the last card is closed.
  for (int i = 0; i < 4 && find_label_text(lv_screen_active(), tr(STR_S_WHY_T)); i++)
    tap_str(STR_C_OK, 3, 6);
#endif
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> the list, page 2 kept
  save("/tmp/sim_sign_back_choose.ppm");            // the page, still on SD
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home (the page IS the chooser now)
  // silent payment send: out0 renders as a tsp1 address with the SP badge+note.
  // the list shows only the first 4 files, so clear the others (all frames above
  // are already saved) to leave zsp-SPAY in row 0 and zzz-UNPRV in row 1.
  sd_unlink("payment-01.psbt");   sd_unlink("payment-01-signed.psbt");
  sd_unlink("risky-STOP.psbt");
  sd_unlink("silly-FEE.psbt");    sd_unlink("silly-FEE-signed.psbt");
  sd_unlink("warn-COMBO.psbt");
  touch(130, 240); pump(3); release(); pump(6);     // Sign again -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab -> the list
  touch(328, 150); pump(3); release(); pump(8);     // zsp-SPAY (row 0) -> SP verify
  save("/tmp/sim_sign_sp.ppm");                      // SP output: the on-chain note
                                                      // moved to DETAILS, so the
                                                      // column fits and needs no scroll
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> the file list
  // The unverified-amount WARNING: a two-input spend from a coordinator that
  // ships bare witness_utxos and nothing else. The row has to be on the verify
  // screen, and the fee has to say unverified, both as the owner reads them.
  touch(328, 216); pump(3); release(); pump(8);     // zzz-UNPRV (row 1) -> CAUTION
  save("/tmp/sim_sign_unproven.ppm");
  must_show("verify (unverified row)", tr(STR_S_C_UNPROVEN));
  must_show("verify (fee unverified)", tr(STR_S_FEE_UNVERIFIED));
  // Its I UNDERSTAND opens the fee sentence instead of accepting, and a tap
  // anywhere but the card's own I UNDERSTAND closes it with the row still
  // open: the slide cannot arm without that sentence having been on glass.
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 40);        // row -> the sentence
  save("/tmp/sim_sign_unproven_card.ppm");
  must_show("unverified ack shows the fee sentence", tr(STR_S_WHY_UNVERIFIED));
  touch(110, 200); pump(3); release(); pump(8);     // a tap on the card body
  must_not_show("card closed by a stray tap", tr(STR_S_WHY_UNVERIFIED));
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 8);         // still open: ask again
  must_show("the sentence again", tr(STR_S_WHY_UNVERIFIED));
  tap_str_nth(STR_C_I_UNDERSTAND, 1, 3, 8);         // the card's own action
  save("/tmp/sim_sign_unproven_ack.ppm");
  must_not_show("accepted only from the card", tr(STR_C_I_UNDERSTAND));
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> the file list

  // Five recipients: more than the panel shows at once, and the only shape on
  // this card that reaches the read-to-the-end gate. HOLD TO SIGN starts inert
  // -- the same "present, in place, visibly inert" state an unacknowledged
  // caution puts it in -- and lights when the list has been read to its end.
  //
  // Before the gate, a destination below the fold was present, scrollable and
  // never looked at while HOLD TO SIGN was live the whole time. The 16-output
  // cap bounds how much can hide, not whether it can, and TOTAL LEAVING sums
  // destinations without naming them.
  touch(328, 282); pump(3); release(); pump(8);     // zzzz-MANY (row 2) -> verify
  save("/tmp/sim_sign_many.ppm");                   // 5 recipients, HOLD inert
  must_show("many recipients", ADDR_FOLD("bc1q00", "8te4", "80jy", "8z30 6fyu"));
  // The locktime badge and the mark beside it. A badge nothing taps is a badge
  // no gate has an opinion about, and this one is the whole point of promoting
  // the fact off the DETAILS deck: the block is on the glass and what a block
  // means is one tap away.
  // The NUMBER, not the sentence. kiss_sign.c drops the word "BLOCK" off this
  // badge on a line that has run out of lane -- a locale whose word for SIGN
  // is long, which is de, nl, ru and cs-CZ -- and keeps the lock and the
  // block, because that pair is the fact and the card one tap away teaches
  // the word. An English needle asserted the degraded form did not exist.
  must_show("locktime badge", "5127853");
#if KISS_NARROW
  // By the block number on the 3.5in. The badge shares the title line with a
  // title of translated width, and ПОДПИСАТЬ put it right of this x.
  tap_label_last("5127853", 40);                    // the card fades in
#else
  touch(386, 40); pump(3); release(); pump(40);   // the card fades in
#endif
  save("/tmp/sim_sign_locktime.ppm");               // what a locktime IS
  must_show("locktime card", "locktime");
  touch_at(SX(400), WT_ACTION_Y + SY(20)); pump(3); release(); pump(8);   // OK
  if (kiss_sign_test_armed()) {
    printf("FAIL: HOLD TO SIGN was live with recipients still under the fold\n");
    return 1;
  }
  // PAGE to the end. The column does not scroll any more: a scroller comes to
  // rest wherever the finger leaves it, so the row at the fold was always
  // sliced through its own address. A page hides the rows that are not on it,
  // so the page IS the window and a whole row is the only thing that can be on
  // the glass. A leftward stroke turns it, and the strands are redrawn every
  // time -- the ones whose rows are off this page fan out dimmed, so the shape
  // of the transaction never leaves while its detail is read.
  for (int f = 0; f < 8 && !kiss_sign_test_armed(); f++) {
    for (int i = 0; i <= 8; i++) { touch(600 - i * 14, 250); pump(3); }
    release(); pump(40);
  }
  save("/tmp/sim_sign_many_end.ppm");               // last recipient, HOLD live
  must_show("many recipients (end)", ADDR_FOLD("bc1q04", "8te4", "80jy", "8z30 6fyu"));
  if (!kiss_sign_test_armed()) {
    printf("FAIL: HOLD TO SIGN still inert after the list was read to its end\n");
    return 1;
  }
  printf("ok: signing waits until every recipient has been on the glass\n");
  tap_str(STR_C_BACK, 3, 6);     // BACK -> the file list

  // Twenty coins swept into one address. The graph draws five rows whatever the
  // count -- first two, the elided middle, last two -- and the middle strand is
  // the only dashed line on the device, so this frame is the only place that
  // renderer path is ever looked at. Row 3, the last of the four the list shows.
  //
  // The two numbers on the group row are the whole reason it is not just a
  // thinner line: sixteen coins is a count nothing else on the screen states,
  // and their total is what stops "16 more" reading as loose change. Both come
  // from the summary, because ins[] holds sixteen of the twenty.
  // zzzzz-MERGE is alone on page two of the four remaining files.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(30);                              // swipe left -> page 2
  touch(328, 150); pump(3); release(); pump(8);     // zzzzz-MERGE -> verify
  save("/tmp/sim_sign_merge.ppm");
  // Digits only. Every other needle here would be a translated word, and
  // wt_fmt_sats groups with the same space in all 21 locales, so these two read
  // identically everywhere: the count of coins the middle strand stands for,
  // and the value they carry. The total is the stronger of the two -- it can
  // only be right if it came from the summary rather than from the four rows
  // the graph can see.
  must_show("twenty coins", "16");                  // the elided count
  must_show("twenty coins", "2 749 257");           // ... and what it is worth
  // The card behind the "?", on the one transaction where the two numbers
  // differ: twenty coins, fourteen addresses. Six of those coins share an
  // address with another, and were joined the day it was handed out twice --
  // this transaction reveals nothing new about them, so the caution does not
  // count them. A card saying "20" here would be inflating the loss it is
  // asking the owner to accept.
  touch(753, 123); pump(3); release(); pump(30);    // "?" -> WHY FLAGGED
  save("/tmp/sim_sign_merge_why.ppm");
  must_show("twenty coins, why", "14");
  tap_str(STR_C_OK, 3, 6);
  if (kiss_sign_test_armed()) {
    printf("FAIL: HOLD TO SIGN was live with the coins-linked bar unacknowledged\n");
    return 1;
  }
  tap_str_nth(STR_C_I_UNDERSTAND, 0, 3, 8);         // I UNDERSTAND -> bar goes green
  save("/tmp/sim_sign_merge_ack.ppm");
  // Then PAGE the output column to its end, because on this transaction
  // whether that is even necessary depends on the locale: "no change, this
  // empties all 20" is one line in English and two in Czech, which is enough
  // to give the column a second page. That is the gate behaving correctly --
  // anything not on this page must be paged to -- so the walk strokes
  // unconditionally rather than asserting a state only English reaches. On a
  // single page graph the stroke is ignored and these are a no-op.
  for (int f = 0; f < 8 && !kiss_sign_test_armed(); f++) {
    for (int i = 0; i <= 8; i++) { touch(600 - i * 14, 250); pump(3); }
    release(); pump(40);
  }
  if (!kiss_sign_test_armed()) {
    printf("FAIL: HOLD TO SIGN still inert after the bar was acked and the "
           "outputs read to their end\n");
    return 1;
  }
  printf("ok: twenty coins elide to five rows, count and total both stated\n");
  // The hold on the one transaction that has a grouped strand. Two paths meet
  // here and nowhere else: the flat two point line, which is how a strand
  // sitting ON the junction row is written, and the dash, which is the only
  // dashed line on the device. The accent drawn over it has to be dashed too --
  // sixteen coins committing must not become one coin committing halfway
  // through a hold.
  // SETTLE FIRST, and this is not decoration. An acknowledgement REPAINTS the
  // verify screen -- the one thing in the app that replaces a live screen
  // without deleting it -- and a press that lands while that is running is
  // dropped by the slider. Without this pump the grip and the drag below did
  // nothing at all: act_for found the action, the coordinates were identical
  // to the working stop 400 lines up, armed was 1, and the knob stayed at rest.
  //
  // The frame this stop exists for is the accent drawn over the DASHED strand
  // mid hold, which is the only dashed line on the device, so it had never
  // been photographed. check_sim_taps is exactly the check for a gesture that
  // did nothing, and it never got to run: it has no `if: always()`, so six
  // steps failing in front of it on CI SKIPPED it, for as long as those were
  // red. A skipped step is not a green one and the summary does not say which
  // it was.
  //
  // pump(8) after a release is the documented number and it is right for a
  // TAP. A gesture after a repaint is the case it does not cover.
  pump(30);
  slide_grip(STR_S_HOLD_TO_SIGN); slide_go(155);
  save("/tmp/sim_sign_merge_hold.ppm");
  // 78 frames, not 8: a lift short of the end banks the travel for 800ms and
  // the fill takes 200 more to run home, so an abandon is only an abandon
  // once both have passed.
  release(); pump(78);
  if (kiss_sign_test_locked()) {
    printf("FAIL: an abandoned hold left twenty coins locked down\n");
    return 1;
  }
  printf("ok: the grouped strand fills and retracts still dashed\n");
  // The only fixture whose input count exceeds what wpsbt_details_t can hold,
  // so it is the only one that reaches S_D_MANYIN_FMT -- the longest formatted
  // line in the sign flow, ~140 bytes in ja, and the case that used to truncate.
  // The details stub lost that coverage when it stopped inventing a count the
  // summary disagreed with; this is where it comes back, on a transaction that
  // genuinely has more inputs than the page can list.
  tap_str(STR_S_DETAILS, 3, 8);
  save("/tmp/sim_sign_merge_details.ppm");
  must_show("twenty coins, details", "20");   // the real count
  must_show("twenty coins, details", "16");   // ... and how many are listed
  tap_str(STR_C_BACK, 3, 8);     // BACK -> verify

  // SIGN FAILED, on the one screen that can honestly produce it: a completed
  // hold whose signing call returns nothing. The graph is left claiming no
  // signature, because none was made. Nothing else in the walk opens this
  // screen -- it was built, translated 21 times and never rendered.
  s_sim_sign_fails = 1;
  slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);    // past the track: signs, or does not
  release(); pump(10);
  save("/tmp/sim_sign_failed.ppm");
  must_show("sign failed", tr(STR_S_FAIL_SIGN));
  // BACK off a failure returns to the list, ON THE PAGE THE FILE CAME FROM.
  // This used to be the one BACK in the flow that meant "abandon SIGN": it
  // unmounted the card and dropped the owner on the home screen, so a
  // transaction that would not sign cost the whole trip back in through SIGN,
  // the card, the list and a swipe. zzzzz-MERGE is alone on page two, which
  // makes this stop the only one that can tell a return to the list from a
  // return to the top of it -- the file is on screen or the page was lost.
  tap_str(STR_C_BACK, 3, 8);     // BACK -> the file list, page two
  // NO save() HERE, and the reason is worth keeping. One was added with this
  // stop and it put German and Dutch one finding over their ceilings each: it
  // was the first frame in the walk to photograph the pager line at a six file
  // count, and in those two locales "dateien 4 bis 6 von 6, unsignierte z..."
  // runs out of lane and ellipsises. That defect is real, it is older than this
  // stop, and it belongs to the translation pass that owns the other ellipsis
  // entries -- but a frame is not what proves this stop anyway. The assertion
  // below reads the list directly, so the photograph bought nothing and cost
  // two locales their ceiling.
  if (!find_label_prefix(lv_screen_active(), "zzzzz-MERGE")) {
    printf("FAIL: BACK off a signing failure did not return to page two\n");
    g_walk_fails++;
  } else {
    printf("ok: a signature that failed costs one screen, not the whole trip\n");
  }
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home

  // The RECEIPT, on the only transaction whose receipt could be wrong: five
  // recipients under a 63 byte filename. Nothing had ever signed a multi output
  // fixture, so the card had only ever been photographed in the shape where it
  // happens to be right.
  //
  // Two faults met on this frame. RECIPIENT GETS carries the total across every
  // destination, and the line under it printed the first address it found and
  // stopped -- so the page an owner keeps stated, as a fact, that the whole
  // amount went to an address that got a fifth of it. And the filename was laid
  // out with no width and no long mode at font28, which at 63 bytes is about
  // 900px on an 800px panel: it ran off both edges, taking the first and last
  // characters with it, which are the two an eye uses to match a name.
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab -> the list
  if (tap_row_prefix("zzzz-MANY")) {
    // The read-to-the-end gate is still in force, so the column has to be
    // PAGED to its end before SLIDE TO SIGN is live. Same strokes as the
    // first visit.
    for (int f = 0; f < 8 && !kiss_sign_test_armed(); f++) {
      for (int i = 0; i <= 8; i++) { touch(600 - i * 14, 250); pump(3); }
      release(); pump(40);
    }
    // A CARD WRITE THAT FAILS AFTER A GOOD SIGNATURE, on the one transaction
    // this walk signs successfully -- so the whole recovery costs no second
    // fixture and no second hold. The fault is one shot (test_fail clears the
    // flag as it fires), which is what makes TRY AGAIN below write for real
    // and land on the receipt every assertion under it already reads.
    //
    // Nothing else in the walk opens this screen, and until it existed the
    // failure it stands for threw the signature away: SIGN FAILED, one BACK,
    // and the owner paying for a second reading of every recipient to get
    // identical bytes back.
    platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_WRITE);
    slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);
    release(); pump(150);                           // past the reveal, no SD
    save("/tmp/sim_sign_held.ppm");
    must_show("held signature", tr(STR_S_HELD_T));
    // The SECOND way off, which is the half a retry alone does not give: a
    // card that will not take the file is walked around with a QR.
    must_show("held signature/the other way out", tr(STR_S_OUT_QR));
    tap_str(STR_C_TRY_AGAIN, 3, 150);               // ...and now it writes
    touch(400, 240); pump(3); release(); pump(20);  // past the arrival motion
    save("/tmp/sim_sign_done_many.ppm");
    // What the card must say, and what it must not. The count comes from the
    // string DETAILS already uses for it, so this needle is the translated one
    // in every locale; the address is the fold the old code drew, and its
    // absence is the whole fix.
    {
      char want[80];
      snprintf(want, sizeof want, tr(STR_S_D_OUTPUTS_FMT), 6u, 1u);
      must_show("receipt/recipient count", want);
    }
    must_not_show("receipt/no first address", "bc1q 00g3");
    // The filename, inside the panel. LV_LABEL_LONG_DOT keeps the label's TEXT
    // whole, so a needle would pass on a label hanging off both edges -- the
    // rendered box is the only thing that can answer this.
    {
      lv_obj_t *fn = find_label_prefix(lv_screen_active(), "zzzz-MANY");
      if (!fn) {
        printf("FAIL: receipt: the signed filename is not on the screen\n");
        g_walk_fails++;
      } else {
        lv_area_t a;
        lv_obj_get_coords(fn, &a);
        if (a.x1 < 0 || a.x2 > SCREEN_W - 1) {
          printf("FAIL: receipt: filename runs %d..%d, off an 800px panel\n",
                 a.x1, a.x2);
          g_walk_fails++;
        }
      }
    }
    tap_str(STR_C_DONE, 3, 6);     // DONE -> home
    // /tmp/simsd outlives the process and sim_fixture_reset only WRITES the
    // fixtures, so a signature left here is an extra row in the file list on
    // the next run -- and every tap in the sign walk that goes by position
    // lands one row off. The walk's own REMOVE step sweeps the earlier
    // signature; this one is made after it, so it clears up after itself.
    {
      char signed_out[384];
      snprintf(signed_out, sizeof signed_out, "%s/%s", SIMSD,
               "zzzz-MANY-recipients-export-from-the-coordinator-ap-signed.psbt");
      unlink(signed_out);
    }
  }

  // The SPARSE list: two files, so no pager -- the rows keep their pitch and
  // the sort hint takes the count line's slot, the only branch with the room
  // to say it. Nothing after this leg reads any of these: sd_clear_psbts()
  // is twenty lines down.
  //
  // FOUR removals, because the fixture set outgrew the two. This leg went on
  // asserting the hint while the card still held four files, which is the
  // PAGER branch -- so the one branch this stop exists to photograph had
  // never once been drawn. It passed anyway, and the way it passed is worth
  // recording: must_show falls back to the needle's head when a label is
  // ellipsised, the head of "unsigned first, then A to Z." is "unsigned
  // first", and the pager line reads "files 1 to 3 of 4, unsigned first" --
  // so the fallback matched a DIFFERENT string and then reported the miss as
  // a CUT finding that did not exist. Dutch is the locale that caught it,
  // because it says "niet-ondertekend eerst" in the count line and
  // "ongetekend eerst" in the hint, and no head of one is inside the other.
  sd_unlink("zzz-UNPRV.psbt");
  sd_unlink("zzzzz-MERGE.psbt");
  sd_unlink("zzzzzz-GARBLE.psbt");
  sd_unlink("zzzzzzz-SIGHASH.psbt");
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab -> the list
  save("/tmp/sim_sign_files_few.ppm");              // 2 rows + the hint line
  must_show("sparse file list", tr(STR_S_FILES_HINT));

  // ---- the two SD dead ends, which nothing had ever opened ----
  //
  // SIGN -> SD CARD with an empty slot, and with a card carrying no
  // transaction. Both render in the SD tab's own lane rather than on a screen
  // of their own, so check_screen_coverage cannot see them: they have no
  // title, and the walk had never built either one.
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home
  sd_clear_psbts();
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab
  save("/tmp/sim_sign_no_psbt.ppm");                // a card, and nothing on it
  must_show("sign/no psbt on the card", tr(STR_S_NO_PSBT_FILES));
  // The card says OPEN CAMERA and the tap has to reach a camera. It used to
  // reach the SCAN QR TAB, whose band then said OPEN CAMERA a second time in
  // the same locale for the same destination -- a second ask that reads as the
  // first tap having failed. Both dead ends are one call to sd_lane_empty, so
  // the two stops here are the same mechanism twice; they are both walked
  // because the acceptance was written about either empty state, and because
  // the return trip differs: this one remounts a card, the next one cannot.
  dead_end_camera("sd dead end: card with nothing on it", STR_S_NO_PSBT_FILES);
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home

  platform_sd_test_set_present(0);                  // the slot, empty
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab
  save("/tmp/sim_sign_no_card.ppm");                // no card at all
  must_show("sign/no card in the slot", tr(STR_S_NO_SD));
  dead_end_camera("sd dead end: nothing in the slot", STR_S_NO_SD);
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home
  platform_sd_test_set_present(1);
  sd_write_psbt_fixtures();      // the card is a fixture again for later steps

  // step 6: Sign via QR — scan (real UR fountain parts injected as if the
  // camera decoded them), verify, sign, animated UR out
  touch(130, 240); pump(3); release(); pump(6);     // Sign tile -> the page
  tap_str(STR_S_SCAN_QR, 3, 30);                    // SCAN QR tab (page was on SD)
  tap_str(STR_S_OPEN_CAM, 3, 6);                    // OPEN CAMERA -> scan screen
  save("/tmp/sim_qr_scan.ppm");

  // What the decoder sees, said in the column beside the box. On the device
  // the camera sets these; here the walk does, one state a stop, so every
  // sentence the status line can wear is drawn and measured on every board.
  kiss_scan_test_state(OSD_SEEN, 60); pump(8);
  save("/tmp/sim_qr_scan_seen.ppm");
  must_show("scan/found", tr(STR_C_OSD_SEEN_T));
  kiss_scan_test_state(OSD_CUTOFF, 200); pump(8);
  save("/tmp/sim_qr_scan_cut.ppm");
  must_show("scan/move back", tr(STR_C_OSD_CUTOFF_T));
  kiss_scan_test_state(OSD_STUCK, 220); pump(8);     // fills the box: a dense code
  save("/tmp/sim_qr_scan_dense.ppm");
  must_show("scan/dense", tr(STR_C_OSD_STUCK_T));
  kiss_scan_test_state(OSD_STUCK, 60); pump(8);      // small in the box
  save("/tmp/sim_qr_scan_small.ppm");
  must_show("scan/small", tr(STR_N_BIGGER));
  // Lost. The line holds for a moment, so a dropped pass is not a flicker,
  // then goes back to waiting, and says what to change once six seconds have
  // found nothing.
  kiss_scan_test_state(OSD_SEARCH, 0); pump(8);
  must_show("scan/held through a dropped pass", tr(STR_C_OSD_SEEN_T));
  pump(100);
  must_show("scan/waiting again", tr(STR_N_WAIT_QR));
  pump(400);
  save("/tmp/sim_qr_scan_hint.ppm");
  must_show("scan/nothing found for a while", tr(STR_N_BIGGER));

  // A pMofN set too large for this device, refused at the first part. The
  // old parser measured only the NUMBER of parts, so a set like this was
  // accepted a QR at a time -- tens of KB of heap taken while the camera
  // streams -- and refused at assemble time, leaving the counter sitting on
  // screen with nothing saying why. One oversize part is now enough.
  {
    char big[7000];
    memset(big, 'A', sizeof big);
    memcpy(big, "p1of4 ", 6);
    big[sizeof big - 1] = 0;
    kiss_scan_inject(big, strlen(big));
    pump(6);
    save("/tmp/sim_qr_too_big.ppm");                // refusal + the way through
    // "too big" used to be G_FW_BIG_H as well -- the firmware oversize heading --
    // so this needle passed on either screen. That one says "file too big" now,
    // which is both unambiguous and more useful: one is a QR payload, the other
    // is a file on a card.
    must_show("scan/too-big", tr(STR_N_TOO_BIG));
  }

  // The same refusal on the UR path, which is the format a coordinator
  // actually animates. It had NO size check: every frame accepted, the counter
  // walking to 100%, and the failure surfacing only after assembly -- where
  // the scan screen backed out, which on glass is indistinguishable from
  // tapping cancel. No save: this is the screen photographed above, reached
  // from the other format, so a second stop would be a copy of that frame and
  // the taps gate would rightly call it a dead interaction.
  {
    uint8_t *big = malloc(QRT_MAX_SIGNED_PSBT);
    if (big) {
      memset(big, 0xA5, QRT_MAX_SIGNED_PSBT);
      memcpy(big, "psbt\xff", 5);
      qrt_encoder_t *enc = qrt_encoder_new(QRT_FMT_UR, big, QRT_MAX_SIGNED_PSBT);
      char part[600];
      if (enc && qrt_encoder_next(enc, part, sizeof part) == 0) {
        kiss_scan_inject(part, strlen(part));
        pump(6);
      }
      must_show("scan/ur-too-big", tr(STR_N_TOO_BIG));
      qrt_encoder_free(enc);
      free(big);
    }
  }

  // And the narrow band the feed-time check cannot see: the declared length is
  // the CBOR wrapper, so a payload a few bytes over the cap fits under the
  // head allowance and assembles. It has to arrive at the same sentence, and
  // the scanner has to still be open behind it -- backing out here is the bug.
  {
    const size_t slack_len = (size_t)QRT_MAX_PSBT + 4;
    uint8_t *slack = malloc(slack_len);
    if (slack) {
      memset(slack, 0xA5, slack_len);
      memcpy(slack, "psbt\xff", 5);
      qrt_encoder_t *enc = qrt_encoder_new(QRT_FMT_UR, slack, slack_len);
      char part[600];
      // Exactly the pure fragments and not one more. The refusal resets the
      // parser so the owner can point the camera somewhere else, so a loop
      // that keeps injecting starts the same set over and paints its progress
      // back over the message -- which is what the first version of this stop
      // measured, and it read as the fix not working.
      const int n = qrt_encoder_parts(enc);
      for (int i = 0; i < n; i++) {
        if (qrt_encoder_next(enc, part, sizeof part) != 0) break;
        kiss_scan_inject(part, strlen(part));
        pump(1);
      }
      must_show("scan/ur-slack-too-big", tr(STR_N_TOO_BIG));
      if (!kiss_scan_active()) {
        printf("FAIL: an assembled oversize UR closed the scanner instead of "
               "saying so\n");
        g_walk_fails++;
      }
      qrt_encoder_free(enc);
      free(slack);
    }
  }

  {
    uint8_t fake[300];
    memset(fake, 0x5A, sizeof fake);
    memcpy(fake, "psbt\xff", 5);
    qrt_encoder_t *enc = qrt_encoder_new(QRT_FMT_UR, fake, sizeof fake);
    char part[600];
    if (enc && qrt_encoder_next(enc, part, sizeof part) == 0) {
      kiss_scan_inject(part, strlen(part));       // one part in: progress shows
      pump(3);
    }
    save("/tmp/sim_qr_scan_part.ppm");
    for (int i = 0; i < 32 && kiss_scan_active(); i++) {
      if (enc && qrt_encoder_next(enc, part, sizeof part) == 0)
        kiss_scan_inject(part, strlen(part));
      pump(2);
    }
    qrt_encoder_free(enc);
  }
  pump(8);
  save("/tmp/sim_qr_verify.ppm");                   // verify screen, source = scan
  slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);    // slide to sign
  // ...then past the reveal as well: the QR path takes a different exit but
  // shares the signing state, so it waits the same beat before leaving.
  // 45 + 120: the hold completes inside the first, and the second has to clear
  // REVEAL_MS (1600ms, 100 frames) before the QR screen exists at all. It used
  // to be 58, which cleared the old 700ms with room to spare and now lands on
  // the reveal -- where BOTH of these saves would photograph the same graph and
  // the taps gate would call them a dead interaction, which is exactly what it
  // did.
  pump(45); release(); pump(120);
  // ...and the same arrival motion on this path, over the QR screen. The code
  // flies to the right column here rather than to a card row, so it is a
  // different handover and gets its own frame -- and the status line says
  // BUILDING THE QR here where the card path says WRITING TO THE CARD, which
  // is the only thing that differs between them.
  //
  // 100, not 40, for the reason the SD stop above carries: 40 landed at 900ms,
  // with two characters of the code out and no sentence. 100 lands at 1860.
  pump(100);
  save("/tmp/sim_qr_arrival.ppm");
  touch(400, 240); pump(3); release(); pump(20);    // any press ends it
  save("/tmp/sim_qr_out1.ppm");                     // animated UR out, first part
  pump(20);                                         // ~320ms: 250ms timer advanced
  save("/tmp/sim_qr_out2.ppm");                     // ...a different part
  touch(206, 258); pump(3); release(); pump(20);    // animated signed QR -> zoom
  save("/tmp/sim_qr_out_zoom.ppm");                 // animation keeps moving enlarged
  touch(763, 35); pump(3); release(); pump(6);      // close on latest frame
  // BY LABEL, not by coordinate. This was touch(530, 270), and the moment the
  // control moved up the tap landed on the note below it and did nothing --
  // silently, because tapping a note is not a failure. The frame after it went
  // on being saved as though the toggle had been pressed.
  tap_str(STR_S_EASY_SCAN, 3, 8);                   // EASY SCAN: sparser, slower QR
  save("/tmp/sim_qr_out_ez.ppm");
  // The panel from the QR side, which nothing had ever opened: sig_fp_open_cb
  // carries which screen built it and sig_help_back_cb rebuilds THAT one, so
  // the SD stop above only ever proved half of it. A BACK landing on the SD
  // screen here would be silent -- both pages are titled SIGNED.
  tap_label_exact("?");                             // ? beside SIGNATURE -> panel
  save("/tmp/sim_qr_sigcheck.ppm");
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> the QR screen again
  must_show("qr screen after the signature panel", tr(STR_S_EASY_SCAN));
  // EASY SCAN was ON when the panel was opened and must still be on. The
  // rebuild used to reset it, silently, on the one screen where the control
  // exists because a phone could not read the fast loop -- and a frame alone
  // cannot say so, because a toggle that came back off looks exactly like a
  // toggle nobody pressed. The word carries WT_FLAG_ACCENT when it is on.
  {
    lv_obj_t *w = find_label_obj_exact(lv_screen_active(), tr(STR_S_EASY_SCAN));
    // The same word cut short by its chip is the same toggle, and the flag is
    // on the label either way (see label_draws_cut).
    if (!w) w = find_label_cut(lv_screen_active(), tr(STR_S_EASY_SCAN));
    if (!w || !lv_obj_has_flag(w, WT_FLAG_ACCENT)) {
      printf("FAIL: EASY SCAN came back OFF from the signature panel\n");
      g_walk_fails++;
    }
  }
  save("/tmp/sim_qr_out_back.ppm");

  // THE RECOVERY FROM THE QR SIDE. The encoder is the last step of this route,
  // so a failure there leaves exactly what a failed card write leaves: a
  // signature that is made and cannot get out. Until the recovery screen
  // existed this was a hand-built dead end whose BACK was close_cb -- the one
  // exit in the flow that unmounted the card, went home, and threw the
  // signature away on the way.
  //
  // The panel's BACK rebuilds this screen through qr_out_screen, which is the
  // only re-entry the walk has, so the fault is armed across it. It is armed
  // AFTER the EASY SCAN check above, because that check needs the rebuild to
  // succeed.
  tap_label_exact("?");                             // ? -> the panel again
  qrt_test_fail_next_encoder();
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> a rebuild that fails
  save("/tmp/sim_qr_held.ppm");
  must_show("held signature, QR side", tr(STR_S_HELD_T));
  // The card is the other way out of a QR that will not build, and it is the
  // half a retry alone does not give.
  must_show("held signature/the card instead", tr(STR_S_OUT_SD));
  // TRY AGAIN first. The fault is one shot, so the second attempt at the same
  // channel is the one that works -- and the QR screen coming back is the
  // proof the signature was still here to encode. Nothing is re-signed: no
  // hold happens between the failure and this frame.
  tap_str(STR_C_TRY_AGAIN, 3, 40);
  touch(400, 240); pump(3); release(); pump(20);    // past the arrival motion
  // NO save() HERE, and it is the same reasoning the receipt's page-two stop
  // records. A new frame is a new stop, and a stop photographs screens no
  // frame had caught before -- which can put a locale over a shrink-only
  // ceiling on a defect older than the change. This one would photograph the
  // QR screen that sim_qr_out1 already holds, from the same builder. The
  // assertion below is what proves the retry, and it reads the screen
  // directly.
  must_show("QR came back from a retry", tr(STR_S_EASY_SCAN));
  // ...and now the OTHER way off the same screen, which needs the failure a
  // second time to get back to it.
  tap_label_exact("?");
  qrt_test_fail_next_encoder();
  tap_str(STR_C_BACK, 3, 8);
  must_show("held signature, second time", tr(STR_S_HELD_T));
  tap_str(STR_S_OUT_SD, 3, 150);                    // ...take the card instead
  touch(400, 240); pump(3); release(); pump(20);    // past the arrival motion
  // Nor here: this is the SD receipt, which sim_sign_done_many already holds
  // from the same builder. What is new is the NAME on it, and a name is what
  // an assertion reads better than a frame does.
  // A scanned transaction has no source file to take a name from, so the
  // signature names itself with its own eight hex. The receipt is the SD one,
  // filename card and all, which is the proof the bytes really went to a file.
  must_show("QR signature saved to the card", tr(STR_S_FILE_CAP));
  tap_str(STR_C_DONE, 3, 6);     // DONE -> home
  // /tmp/simsd outlives the process, and every tap in the sign walk's list
  // goes by COORDINATE -- so a row left here lands the next run's taps one
  // row off, silently. The name is the signature's own hex, which this walk
  // cannot know in advance, so the sweep goes by shape: eight characters and
  // the suffix every signed output carries.
  {
    DIR *d = opendir(SIMSD);
    struct dirent *de;
    while (d && (de = readdir(d)) != NULL) {
      size_t n = strlen(de->d_name);
      if (n == 8 + 12 && strcmp(de->d_name + 8, "-signed.psbt") == 0)
        sd_unlink(de->d_name);
    }
    if (d) closedir(d);
  }
  save("/tmp/sim_qr_end.ppm");

  // The ownership refusal, both of its shapes. Delivered by QR and not by a
  // file on purpose: the whole sign walk taps the SD list by COORDINATE, so
  // two more fixtures on the card would move every row after them and the
  // gate would report a dozen screens as changed when nothing about them was.
  //
  // This is the STOP an owner standing in the wrong keys arrives at, and until
  // now it was a verdict with no next step and no figures. It carries both
  // fingerprints now, so the walk has to see them: that they DIFFER on one
  // screen and that only one is drawn on the other is the whole point, and a
  // frame is the only thing that can say so.
  //
  // The third is an input that arrives already finished. It is not a question
  // of whose keys, so it must say its own sentence and neither of theirs.
  for (int shape = 0; shape < 3; shape++) {
    static const char *const FIXTURE[] = { "NOTMINE", "NOKEYS", "FINAL" };
    touch(130, 240); pump(3); release(); pump(6);   // Sign tile -> the page
    tap_str(STR_S_SCAN_QR, 3, 30);                  // the airgap tab
    tap_str(STR_S_OPEN_CAM, 3, 6);                  // OPEN CAMERA -> scan screen
    uint8_t body[300];
    memset(body, 0x5A, sizeof body);
    memcpy(body, "psbt\xff", 5);
    memcpy(body + 8, FIXTURE[shape], strlen(FIXTURE[shape]));
    qrt_encoder_t *enc = qrt_encoder_new(QRT_FMT_UR, body, sizeof body);
    char part[600];
    for (int i = 0; i < 32 && enc && kiss_scan_active(); i++) {
      if (qrt_encoder_next(enc, part, sizeof part) != 0) break;
      kiss_scan_inject(part, strlen(part));
      pump(2);
    }
    qrt_encoder_free(enc);
    pump(8);
    if (shape == 0) {
      save("/tmp/sim_sign_stop_fp.ppm");            // two codes, and the diff
      must_show("sign/stop-ownership", tr(STR_S_STOP_ASKS));
    } else if (shape == 1) {
      save("/tmp/sim_sign_stop_nofp.ppm");          // one code, nothing to diff
      must_show("sign/stop-no-derivation", tr(STR_S_STOP_NOFP_B));
    } else {
      save("/tmp/sim_sign_stop_final.ppm");
      must_show("sign/stop-final", tr(STR_P_IN_FINAL));
      must_not_show("sign/stop-final", tr(STR_S_STOP_ASKS));
      must_not_show("sign/stop-final", tr(STR_S_STOP_NOFP_B));
    }
    tap_str(STR_C_BACK, 3, 6);                      // -> the sign page
    tap_str(STR_C_BACK, 3, 6);                      // -> home
  }

  // ---- ecash: the vault page's QRs, through SIGN's scanner ----
  // The page sends JSON as pMofN frames, so the scanner hands it to the ecash
  // screens instead of the PSBT parser: the key it asks for, a spend reviewed
  // and slid to sign, the answer QR, and a refusal. The review numbers are the
  // stub's (21 leaving, 42 back); kisstest proves the real ones.
  {
    static const char *const ec_req[3] = {
      "{\"v\":1,\"want\":\"key\"}",
      "{\"v\":1,\"mint\":\"https://testnut.cashu.space\"}",
      "{\"v\":1,\"REFUSE\":1}",
    };
    for (int k = 0; k < 3; k++) {
      touch(130, 240); pump(3); release(); pump(6);   // Sign tile -> the page
      tap_str(STR_S_SCAN_QR, 3, 30);
      tap_str(STR_S_OPEN_CAM, 3, 6);
      char b64[128], frame[160];
      qrt_b64_encode((const uint8_t *)ec_req[k], strlen(ec_req[k]), b64, sizeof b64);
      snprintf(frame, sizeof frame, "p1of1 %s", b64);
      kiss_scan_inject(frame, strlen(frame));
      pump(30);
      if (k == 0) {
        save("/tmp/sim_ecash_key.ppm");
        must_show("ecash/key title", tr(STR_EC_KEY_T));
        must_show("ecash/key note", tr(STR_EC_KEY_NOTE));
        tap_str(STR_C_DONE, 3, 6);                    // DONE -> the SIGN page
      } else if (k == 1) {
        save("/tmp/sim_ecash_spend.ppm");
        must_show("ecash/spend title", tr(STR_EC_SPEND_T));
        must_show("ecash/spend sending", "21 sat");
        must_show("ecash/spend back", "42 sat");
        slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);
        pump(45); release(); pump(60);
        save("/tmp/sim_ecash_signed.ppm");
        must_show("ecash/signed title", tr(STR_S_SIGNED_T));
        must_show("ecash/signed note", tr(STR_EC_ANSWER_NOTE));
        tap_str(STR_C_DONE, 3, 6);
      } else {
        save("/tmp/sim_ecash_refused.ppm");
        must_show("ecash/refused title", tr(STR_EC_SPEND_T));
        must_show("ecash/refused state", tr(STR_EC_NO_T));
        must_show("ecash/refused reason", tr(STR_EC_NO_OURS));
        tap_str(STR_C_BACK, 3, 6);                    // BACK -> the SIGN page
      }
      must_show("ecash/back on the SIGN page", tr(STR_S_SCAN_QR));
      tap_str(STR_C_BACK, 3, 6);                      // BACK -> home
    }
  }

  // ---- a message signed at an address: SIGN's MESSAGE tab ----
  // One QR code of text through the message scan: a short message reviewed
  // and slid to sign, the signature, a long message paged with the slide on
  // its last page only, and two refusals (a code that is not a request, and a
  // message with a character the signer does not show). The address is the
  // stub's and the signature a fixed one; kisstest proves the real ones.
  {
    const unsigned long ms_f0 = g_pumped;
    static char ms_long[1400];
    {
      // Sentences that name their own number, so a page can be asked for the
      // exact line that must be on it, and one last word that cannot be cut
      // in two: on a small screen the last sentence itself runs over a page.
      size_t o = (size_t)snprintf(ms_long, sizeof ms_long,
                                  "signmessage m/84h/%dh/0h/1/7 ascii:",
                                  kiss_testnet() ? 1 : 0);
      for (int i = 1; i <= 24 && o + 60 < sizeof ms_long; i++)
        o += (size_t)snprintf(ms_long + o, sizeof ms_long - o,
                              "L%02d: this line of the statement is here to be read.%s",
                              i, i == 24 ? " [END]" : (i % 6 == 0 ? "\n\n" : " "));
    }
    char ms_short[96], ms_chars[96];
    snprintf(ms_short, sizeof ms_short,
             "signmessage m/84h/%dh/0h/0/5 ascii:I own this address.\nSigned on 2026-12-05.",
             kiss_testnet() ? 1 : 0);
    snprintf(ms_chars, sizeof ms_chars,
             "signmessage m/84h/%dh/0h/0/5 ascii:caf\xC3\xA9 at noon",
             kiss_testnet() ? 1 : 0);
    const char *const ms_req[4] = {
      ms_short, ms_long,
      "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu",
      ms_chars,
    };
    for (int k = 0; k < 4; k++) {
      touch(130, 240); pump(3); release(); pump(6);   // Sign tile -> the page
      tap_str(STR_S_MSG_TAB, 3, 30);                  // the MESSAGE tab
      if (k == 0) {
        save("/tmp/sim_msg_tab.ppm");
        must_show("msg/tab line", tr(STR_MS_TAB_LINE));
      }
      tap_str(STR_S_OPEN_CAM, 3, 6);                  // OPEN CAMERA -> the scan
      if (k == 0) {
        save("/tmp/sim_msg_scan.ppm");
        must_show("msg/scan note", tr(STR_N_FOR_MSG));
      }
      kiss_scan_inject(ms_req[k], strlen(ms_req[k]));
      pump(30);
      if (k == 0) {
        save("/tmp/sim_msg_review.ppm");
        must_show("msg/review title", tr(STR_MS_T));
        must_show("msg/review receive number", "receive address #5");
        must_show("msg/review message line 1", "I own this address.");
        must_show("msg/review message line 2", "Signed on 2026-12-05.");
        must_show("msg/review slide", tr(STR_S_HOLD_TO_SIGN));
        must_not_show("msg/review one page has no page count", "1 of 1");
        slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);
        pump(45); release(); pump(60);
        save("/tmp/sim_msg_signature.ppm");
        must_show("msg/signature title", tr(STR_MS_SIG_T));
        must_show("msg/signature note", tr(STR_MS_SIG_NOTE));
        must_show("msg/signature text", "IHODzjDtbbZLWluvnq8q");
        tap_str(STR_C_DONE, 3, 6);                    // DONE -> the SIGN page
      } else if (k == 1) {
        save("/tmp/sim_msg_page1.ppm");
        must_show("msg/long change number", "change address #7");
        must_show("msg/long first line", "L01:");
        must_show("msg/long page count", "1 of ");
        must_show("msg/long next", tr(STR_MS_NEXT));
        must_not_show("msg/long no slide before the last page",
                      tr(STR_S_HOLD_TO_SIGN));
        must_not_show("msg/long the end is not on page 1", "[END]");
        // A double tap on NEXT PAGE turns one page, not two: the second tap
        // lands inside the new page's hold and is not taken.
        tap_str(STR_MS_NEXT, 3, 3);
        tap_str(STR_MS_NEXT, 3, 30);
        must_show("msg/long double tap turns one page", "2 of ");
        must_not_show("msg/long double tap does not turn two", "3 of ");
        // Page by page to the end: the slide appears with the last line and
        // never before it.
        int turns = 0;
        while (turns < 40 &&
               !find_label_text(lv_screen_active(), tr(STR_S_HOLD_TO_SIGN))) {
          must_not_show("msg/long no end without the slide",
                        "[END]");
          tap_str(STR_MS_NEXT, 3, 30);   // a page holds 300 ms before it turns
          turns++;
        }
        save("/tmp/sim_msg_page_last.ppm");
        must_show("msg/long the end is on the last page", "[END]");
        must_show("msg/long slide on the last page", tr(STR_S_HOLD_TO_SIGN));
        must_not_show("msg/long no next on the last page", tr(STR_MS_NEXT));
        if (turns < 1) {
          printf("FAIL: msg/long message was not paged\n");
          g_walk_fails++;
        }
        // A stroke right turns back one page, and the slide goes with it.
        for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
        release(); pump(30);
        must_not_show("msg/long swipe back leaves the last page",
                      tr(STR_S_HOLD_TO_SIGN));
        must_show("msg/long swipe back shows next again", tr(STR_MS_NEXT));
        tap_str(STR_MS_NEXT, 3, 30);
        pump(30);                    // past the slide's deaf moment after a turn
        slide_grip(STR_S_HOLD_TO_SIGN); slide_go(320);
        pump(45); release(); pump(60);
        must_show("msg/long signed", tr(STR_MS_SIG_T));
        tap_str(STR_C_DONE, 3, 6);
      } else {
        save(k == 2 ? "/tmp/sim_msg_refused.ppm" : "/tmp/sim_msg_refused_chars.ppm");
        must_show("msg/refused title", tr(STR_MS_T));
        must_show("msg/refused state", tr(STR_EC_NO_T));
        must_show("msg/refused reason",
                  tr(k == 2 ? STR_MS_NO_FORMAT : STR_MS_NO_CHARS));
        must_not_show("msg/refused has no slide", tr(STR_S_HOLD_TO_SIGN));
        tap_str(STR_C_BACK, 3, 6);                    // BACK -> the SIGN page
      }
      must_show("msg/back on the MESSAGE tab", tr(STR_MS_TAB_LINE));
      tap_str(STR_S_SCAN_QR, 3, 30);   // leave SIGN on its first tab, as found
      tap_str(STR_C_BACK, 3, 6);                      // BACK -> home
    }
    pump_phase(ms_f0);
  }

  // Receive lands past the highest address used or shown. Every detail keeps
  // the same privacy reminder visible; it does not claim an offline signer
  // knows whether this particular address received a payment.
  touch(310, 240); pump(3); release(); pump(6);     // Receive tile -> detail landing
  save("/tmp/sim_recv_fresh.ppm");                  // freshest address, one screen
  // The popover: page-aligned fives now, with pager rows -- the way to go
  // BACK an index without leaving the tab, and the window holds still under
  // the finger instead of re-centring on every pick.
  // DECIDED: a frame saved too soon photographs the OUTGOING pane, and reads as a
  // layout bug rather than a timing one.
  // pump(30), not 20. The outgoing pane leaves on a per row stagger --
  // (n-1) * MO_OUT_STEP + MO_OUT_MS, which is 330ms for a six row detail pane
  // against 320ms of pump -- so the old count photographed the previous screen
  // still fading through this one. Invisible until overlapcheck learned to
  // read spangroups: the ghost is a folded address, and a spangroup was not
  // text to any check on the list.
  touch(350, 128); pump(3); release(); pump(30);    // ADDRESS #N -> index popover
  save("/tmp/sim_recv_full.ppm");
  touch(446, 170); pump(3); release(); pump(20);    // pick the first offered
  tap_str(STR_R_NEXT_ADDR, 3, 8);   // NEXT ADDRESS -> next unused index
  save("/tmp/sim_recv_reminder.ppm");               // same layout, different address text
  tap_str(STR_R_NEXT_ADDR, 3, 8);   // NEXT ADDRESS again
  save("/tmp/sim_recv_next.ppm");
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> home

  // settings: the five section tabs. Direction 1b shows ONE group at a time,
  // so a group that is not open is a group no gate can question -- which is
  // why all five get a frame here before anything else is tapped. This is the
  // same blind spot check_screen_coverage.py exists for, one level down: not a
  // screen nobody opens, but a THIRD of a screen nobody opens.
  // 50, not 6: the def list runs the KEYS entry stagger on a fresh open, and
  // six frames photographs rows part faded and a sub mid travel.
  touch(670, 240); pump(3); release(); pump(50);    // Settings tile
  save("/tmp/sim_settings.ppm");                    // SIGNER: network and address type
  // The deck: on a page whose tabs hold no pages, a stroke IS a tab step.
  // Left onto SECURITY and right back, so both directions are exercised on
  // the page with the most tabs.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("settings/swipe to security", tr(STR_WI_ROW));
  save("/tmp/sim_settings_swipe.ppm");
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("settings/swipe back to signer", tr(STR_G_TESTNET_NOTE));
  set_tab(SET_SECURITY);
  save("/tmp/sim_settings_security.ppm");           // WAYS IN: no value, lamp or dot
  set_tab(SET_BACKUP);
  save("/tmp/sim_settings_backup.ppm");             // paper unchecked, storage on plain flash
  set_tab(SET_DEVICE);
  save("/tmp/sim_settings_device.ppm");             // firmware, this device, terms
  set_tab(SET_NOUNDO);
  save("/tmp/sim_settings_noundo.ppm");             // one card, its reason, one button

  // The bench failure, gated: NO UNDO is mostly empty glass, and a press on
  // empty glass used to find no object and emit no gesture -- so the deck
  // could be swiped INTO this tab and never out. Both strokes start at
  // (.,250), on the card's dead middle, which is exactly the surface that
  // was dead.
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("settings/swipe out of no undo", tr(STR_I_ROW_DEVICE_SUB));
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("settings/swipe back into no undo", tr(STR_I_ERASE_BTN));

  // The [ ? ] on SETTINGS -- the second page carrying one, which is what
  // proves the idiom is an idiom and not a KEYS feature. Toggling back lands
  // on the tab it left, NO UNDO, because [ ? ] is not a section.
  touch(720, 85); pump(3); release(); pump(45);   // 45: the fact rows land on the stagger
  save("/tmp/sim_settings_what.ppm");
  must_show("settings/help head", tr(STR_G_HELP_HEAD));
  touch(720, 85); pump(3); release(); pump(45);   // 45 outlasts the exit stagger

  // The stroke reaches [ ? ] now -- the bench: "i cant swipe to the question
  // mark". Still on NO UNDO: left past the deck's end opens the explainer,
  // and a right stroke on the explainer is the way back to the tab it left.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("settings/swipe past no undo opens help", tr(STR_G_HELP_HEAD));
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);
  must_show("settings/swipe closes help", tr(STR_I_ERASE_BTN));

  // The attention chip, which nothing had ever tapped. It is the one thing
  // paying for a collapsed group -- a caution two tabs away is invisible
  // without it -- and check_screen_coverage.py counts SCREENS, so a control
  // with no stop is a control with no opinion attached. Tapped from NO UNDO,
  // which is as far from BACKUP as the strip goes.
  touch_at(SX(150), WT_ACTION_Y + SY(26)); pump(3); release(); pump(50);
  save("/tmp/sim_settings_attn.ppm");               // -> BACKUP, the leftmost mark
  // The LEFTMOST lit dot. SECURITY never carries one now: the way in is not
  // counted, because a mark that read whether a word is stored would tell
  // whoever holds the decoy that a real signer exists.
  must_show("the attention chip lands on the leftmost flagged group",
            tr(STR_I_ROW_WORDS));
  // And tapped AGAIN, already on the group it points at: nothing arrives, the
  // cautions are simply pointed at where they stand. Captured raw rather than
  // saved, because the frame that proves it is mid pulse and a settled one is
  // by design identical to the stop above.
  // The 3.5in's pulse runs at half length (WT_MOTION_MS), so its peak is half
  // as far in; here and at the two raw shots below.
  touch_at(SX(150), WT_ACTION_Y + SY(26)); pump(3); release(); pump(KISS_NARROW ? 7 : 14);
  shot_raw("sim_settings_attn_again.ppm");
  pump(40);
  set_tab(SET_SIGNER);

  // A fingertip that lands just off a tab still opens it, above and below.
  // Below stops short of halfway to the first row, which is nearer after that.
  for (int t = 0; t < 2; t++)
    for (int side = 0; side < 2; side++) {
      const int key = SET_TAB_KEY[t ? SET_SECURITY : SET_DEVICE];
      lv_obj_t *b = ctrl_for(tr(key), "near miss");
      if (!b) continue;
      lv_area_t a; lv_obj_get_coords(b, &a);
      touch_at((a.x1 + a.x2) / 2, side ? a.y2 + SY(6) : a.y1 - SY(8));
      pump(3); release(); pump(50);
      must_show(side ? "tabs/tapped just below" : "tabs/tapped just above",
                tr(t ? STR_I_ROW_AUDIT : STR_I_ROW_FW));
      set_tab(SET_SIGNER);
    }

  // The exchange itself, caught part way through: two lanes of rows on screen
  // at once, the arriving group coming in from the side of the strip the
  // finger moved towards while the one it replaces leaves the other way.
  // Written raw and not saved, for the reason shot_raw gives.
  tap_str(SET_TAB_KEY[SET_DEVICE], 3, KISS_NARROW ? 5 : 10);
  shot_raw("sim_settings_mid.ppm");
  pump(50);                                         // and let it settle again
  // And the caution, at the top of its one pulse: 260ms after the row it
  // belongs to has landed, which on the first row of SECURITY is 480ms in.
  tap_str(SET_TAB_KEY[SET_SECURITY], 3, KISS_NARROW ? 15 : 30);
  shot_raw("sim_settings_pulse.ppm");
  pump(50);

  // SIM_TABGIF=1 records every frame of one tab change, one per 16ms tick, the
  // way the reveal capture does. It is the only honest picture of motion -- a
  // still says where a row got to, never how it got there -- and it is behind
  // an env var because 55 frames is 60MB nobody wants on an ordinary run.
  if (getenv("SIM_TABGIF")) {
    // Two, because the page has two entrances. An ordinary group slides in
    // from the side you tapped towards; NO UNDO rises instead, and is the only
    // one that does.
    static const struct { int to; const char *fmt; } REC[2] = {
      { SET_DEVICE, "sim_tabmove_%03d.ppm" },
      { SET_NOUNDO, "sim_tabundo_%03d.ppm" },
    };
    for (int r = 0; r < 2; r++) {
      uint32_t base = 0, peak = 0;
      int first = -1, last = -1;
      set_tab(SET_SIGNER);
      tap_str(SET_TAB_KEY[REC[r].to], 3, 0);
      for (int i = 0; i < 56; i++) {
        char nm[48];
        snprintf(nm, sizeof nm, REC[r].fmt, i);
        shot_raw(nm);
        // What the exchange COSTS, which is the one question the handoff left
        // to the bench and no gate can answer: two lanes of rows exist at once
        // for ~200ms, and the pool is 126K with an assert rather than a NULL
        // at the bottom of it. Sampled here because this is the only place the
        // walk sits inside a transition instead of stepping over it.
        {
          lv_mem_monitor_t m;
          lv_mem_monitor(&m);
          uint32_t used = (uint32_t)(m.total_size - m.free_size);
          if (!i) base = used;
          if (used > peak) peak = used;
          if (used > base + 2000) { if (first < 0) first = i; last = i; }
        }
        pump(1);
      }
      printf("[tabcost] %-8s settled %u  peak %u  (+%u, %u%%)  "
             "two lanes for %dms of a %uK pool\n",
             REC[r].to == SET_NOUNDO ? "NO UNDO" : "ordinary",
             base, peak, peak - base, base ? (peak - base) * 100 / base : 0,
             first < 0 ? 0 : 16 * (last - first + 1),
             (unsigned)(126136 / 1024));
    }
    set_tab(SET_SIGNER);
  }

  // Four tabs faster than any of them settles. This is the case that crashes a
  // transition if the interrupt path is wrong: two lanes are alive, a callback
  // is pending against the one leaving, and the tap deletes both. The frame
  // afterwards is the assertion -- if anything were left animating, or freed
  // and still animated, this is not a settled DEVICE page.
  for (int t = SET_SECURITY; t <= SET_NOUNDO; t++) {
    tap_str(SET_TAB_KEY[t], 2, 2);
  }
  set_tab(SET_DEVICE);
  save("/tmp/sim_settings_fasttab.ppm");            // four tabs in 250ms, then DEVICE
  set_tab(SET_SIGNER);

  // The picked theme reaches the ORDINARY cards on this page, and stops at the
  // ones carrying a status. Asserted rather than photographed: a frame in MONO
  // cannot show which rim moved, and the whole property is about what happens
  // when a different dot is tapped.
  {
    // WT_FLAG_ACCENT, not _BORDER. 1b tints no border with the accent: the
    // selected tab wears WT_EDGE and so does every value chip, because a tab
    // strip says where you ARE, which is neither a status nor an action. What
    // carries the theme now is the chevron on every row, which is accent INK
    // -- so the flag to look for, and the property to check, both moved.
    lv_obj_t *scr = lv_screen_active();
    lv_obj_t *ord = find_flagged(scr, WT_FLAG_ACCENT);
    if (!ord) {
      printf("FAIL: no accent-flagged chrome on the settings page\n");
      return 1;
    }
    const int was = wt_accent_get();
    wt_accent_set(was == WT_ACC_GREEN ? WT_ACC_ORANGE : WT_ACC_GREEN);
    wt_accent_restyle(scr);
    pump(2);
    if (!lv_color_eq(lv_obj_get_style_text_color(ord, LV_PART_MAIN),
                     wt_accent())) {
      printf("FAIL: ordinary settings chrome did not take the new accent\n");
      return 1;
    }
    save("/tmp/sim_settings_accent.ppm");
    wt_accent_set(was);
    wt_accent_restyle(scr);
    pump(2);
    printf("ok: settings cards follow the accent, status rows keep their own\n");
  }

  // STORAGE is the one pick on the page that still LEAVES it. Every other row
  // resolves under the finger; this one moves where the recovery words live,
  // so it keeps a screen naming all three destinations and, behind that, the
  // confirmation and the 1500ms hold it has always had.
  set_tab(SET_BACKUP);
  // The "?" beside SEED WORDS: what a seed IS, on the row that names one.
  // The chip sits 14 past the value, the same lane wt_def_row_help uses
  // everywhere -- and the row's value here is a WORD, so measure it.
  {
    const char *v = tr(kiss_ui_backup_checked() ? STR_I_WORDS_OK_VAL
                                                : STR_I_WORDS_NO_VAL);
    lv_point_t vs;
    // chrome23, the CLOSED row's rung. This measured at chrome28 and the tap
    // landed short of the chip the day the closed value moved down a rung --
    // and a missed tap does not fail here, it derails: every later save()
    // photographs the cover and every later needle fails somewhere else.
    lv_text_get_size(&vs, v, wt_chrome23(v), 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    // Row 0 carries a lamp, so the value starts 20 past DEF_VAL_X. The
    // measured width is on this board's canvas already; the offsets are not.
    touch_at(SX(48 + 238 + 20) + vs.x + SX(14 + 15), SET_DEF_Y(2, 0));
    pump(3); release(); pump(8);
  }
  pump(25);                                          // the card animates in
  save("/tmp/sim_settings_whatseed.ppm");
  must_show("seed words help", tr(STR_W_WHATSEED_S));
  tap_str(STR_C_OK, 3, 8);

  // AUDIT's second door WAS here, on the tab that holds the seed, and the
  // stop photographed the trail naming the tab it was opened from. There is
  // one door now and it is on DEVICE, so there is one trail and one stop.

  def_go(2, 1);                                      // storage row -> the chooser
  save("/tmp/sim_storage_choose.ppm");               // three modes, FLASH ticked
  // Same page, encryption ON: the storage row's sub-line stops cautioning. The
  // shim used to be hardcoded 0, so only the cautioned render existed.
  tap_str(STR_C_BACK, 3, 8);                         // the live mode is inert
  s_sim_flash_enc = 1;
  kiss_settings_sim_reopen();
  pump(8);
  save("/tmp/sim_settings_backup_enc.ppm");          // "on this chip, encrypted", no tint
  s_sim_flash_enc = 0;
  kiss_settings_sim_reopen();
  pump(8);

  set_tab(SET_DEVICE);
  // THREE rows on this tab: FIRMWARE, THIS DEVICE, TERMS.
  //
  // TERMS first -- the reference for an owner who wants to READ the words
  // rather than meet them one screen at a time.
  def_row(3, 2);
  pump(30);
  save("/tmp/sim_terms_p1.ppm");                     // SEED WORDS .. CHANGE
  // By the VALUE: "SEED WORDS" is a caption several screens carry, and a
  // needle two keys share passes on whichever shows either.
  must_show("terms/page one", tr(STR_T_SEED_VAL));
  must_not_show("terms/page one has no page two", tr(STR_T_DECOY_VAL));
  // A left stroke turns the page. Not a scroll: wt_screen is deliberately
  // not scrollable, and a scrolling list eats every stroke a few pixels in.
  // FOUR to a page, so ten terms are three pages and THE DECOY is on the
  // last one.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(40);
  save("/tmp/sim_terms_p2.ppm");                     // CHANGE .. ACCOUNT
  must_show("terms/page two", tr(STR_T_CHANGE_VAL));
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(40);
  save("/tmp/sim_terms_p3.ppm");                     // ENTROPY, THE DECOY
  // By the VALUE here too, for the reason page one already gives, and it is
  // not hypothetical: THE DECOY and DECOY are one word in EIGHT locales --
  // cs-CZ, hr-HR, ja, ko, pl, ru, tr and zh-CN all render T_DECOY_CAP and
  // D_SPARE identically, because none of them has a definite article to carry
  // the difference English does. Turkish is where it was caught: both are
  // "YEM", so the needle passed on whichever screen showed either, and the
  // ambiguity guard failed the run rather than let it. T_DECOY_VAL is unique
  // in all 21 and sits on the same card.
  must_show("terms/page three", tr(STR_T_DECOY_VAL));
  tap_str(STR_C_BACK, 3, 20);                        // -> Settings, DEVICE tab
  set_tab(SET_DEVICE);
  def_row(3, 1);                                     // This device -> the facts
  // The five rows enter on a 42ms stagger, so the frame has to wait for the
  // last one: saving straight after the tap photographed two rows and three
  // ghosts, which is a picture of the animation rather than of the page.
  pump(30);
  save("/tmp/sim_device.ppm");                       // build, enc, radio, noise
  must_show("device/build", tr(STR_I_DEV_BUILD));
  must_show("device/radio", tr(STR_I_DEV_RADIO));
  must_show("device/randomness", tr(STR_I_DEV_RANDOM));
  tap_label_exact("?");
  pump(30);
  save("/tmp/sim_device_radio_help.ppm");
  must_show("device/radio help", "ESP32-C6");
  tap_str(STR_C_OK, 3, 20);
  must_show("device/after radio help", tr(STR_I_DEV_BUILD));
  // NO CARD ROW HERE any more. The card page has one door and it is on the
  // storage chooser, which is the screen already about the card.
  tap_str(STR_C_BACK, 3, 8);                        // -> Settings, DEVICE tab

  set_tab(SET_BACKUP);
  def_go(2, 1);                                      // -> the chooser
  tap_str(STR_I_CARD_SUB, 3, 8);                     // the card, on FLASH
  save("/tmp/sim_sdinfo.ppm");
  must_show("sdinfo/psbt row", tr(STR_G_SD_ROW_PSBT));
  tap_str(STR_C_BACK, 3, 8);                        // -> the chooser
  platform_sd_test_set_present(0);                  // the slot, empty
  tap_str(STR_I_CARD_SUB, 3, 8);
  save("/tmp/sim_sdinfo_nocard.ppm");               // the why pair
  must_show("sdinfo/nocard", tr(STR_G_FW_NOCARD_H));
  platform_sd_test_set_present(1);
  tap_str(STR_C_BACK, 3, 8);                        // -> the chooser
  set_row(1);                                        // SD CARD -> confirmation
  save("/tmp/sim_storage_confirm_sd.ppm");
  tap_str(STR_G_STORAGE_HOLD_MOVE, 30, 6);    // no travel: no migration
  save("/tmp/sim_storage_hold_noop.ppm");
  slide_fire(STR_G_STORAGE_HOLD_MOVE);        // deliberate slide -> success
  save("/tmp/sim_storage_sd_ok.ppm");
  tap_str(STR_C_OK, 3, 8);     // OK -> Settings, on the tab it was picked from
  save("/tmp/sim_settings_sd.ppm");                 // the chip reads SD CARD
  // The home now carries the SD-storage badge (accent, breathing while the
  // card is in). Pop out to capture it, then return to migrate back to FLASH.
  tap_str(STR_C_BACK, 3, 8);      // Settings BACK, right corner -> home
  save("/tmp/sim_home_sd.ppm");                      // SD storage badge on home
  // The battery beside it, at its widest: a full cell with the cable in, so
  // the overlap gate measures the longest the line gets against the theme
  // cluster. Then no cell again, which is the board as it ships and what
  // every other home frame shows. A board with no power chip has no badge to
  // draw, and saves the frame above again.
#if KISS_PMIC
  extern void kiss_home_refresh(void);               // main.h, which this file
  const kiss_batt_t batt = {.present = true, .usb = true, .pct = 100};
  kiss_board_batt_sim(&batt);                        // does not otherwise need
  kiss_home_refresh(); pump(4);
#endif
  save("/tmp/sim_home_batt.ppm");                    // 100% on USB; unchanged with no power chip
#if KISS_PMIC
  must_show("home/battery", "100%");
  kiss_board_batt_sim(NULL);
  kiss_home_refresh(); pump(4);
#endif
  touch(670, 240); pump(3); release(); pump(6);     // Settings tile -> Settings
  // CARD INFO while the words live on the card: the sealed row, green tick.
  set_tab(SET_BACKUP);
  def_go(2, 1);
  tap_str(STR_I_CARD_SUB, 3, 8);
  save("/tmp/sim_sdinfo_sealed.ppm");               // kiss-seed.enc, present
  must_show("sdinfo/sealed", SDSEED_FILENAME);
  // The trail says where the owner came from, and BACK goes back there.
  must_show("sdinfo/from storage", tr(STR_I_TAB_BACKUP));
  tap_str(STR_C_BACK, 3, 8);                        // -> the chooser
  must_show("sdinfo/back to chooser", tr(STR_I_STORE_AMN_SUB));
  // THE CHOOSER'S OWN BAND, with the keys on the card: the card page's only
  // door. The stop is here rather than on the FLASH visits above because this
  // is the state where the sealed file row also renders.
  save("/tmp/sim_storage_chooser_sd.ppm");
  must_show("chooser/card door", tr(STR_I_CARD_SUB));
  set_row(0);                                        // FLASH
  slide_fire(STR_G_STORAGE_HOLD_MOVE);
  tap_str(STR_C_OK, 3, 8);     // back on FLASH

  // The two verdicts that are not success. Both were built, translated 21
  // times and never rendered, and they are the two the owner most needs to
  // read correctly: one says the keys did not move, the other says they did
  // move and something was left behind. Nothing in this walk could tell them
  // apart, because neither had ever been on screen.
  //
  // STORAGE NOT CHANGED: the destination never became durable, so the keys
  // are still exactly where they were. Mode write fails, nothing is published.
  s_sim_move_rc = WSEED_ERR_SD_IO;
  def_go(2, 1);
  set_row(1);                                        // SD CARD -> confirmation
  slide_fire(STR_G_STORAGE_HOLD_MOVE);
  save("/tmp/sim_storage_fail.ppm");
  // The title, not the body: wt_why_body splits a two paragraph string across
  // labels, and it is the verdict in the heading that must be the right one.
  must_show("storage fail", tr(STR_G_STORAGE_FAIL_T));
  tap_str(STR_C_OK, 3, 8);     // OK -> Settings, still FLASH
  must_show("storage unchanged", tr(STR_W_KEEP_BTN));

  // MOVE NOT CONFIRMED: written and not read back, or an erase that began
  // and did not finish. The words are held for the session; neither
  // "moved" nor "nothing moved" is true.
  s_sim_move_rc = WSEED_ERR_RECOVER;
  def_go(2, 1);
  set_row(1);                                        // SD CARD
  slide_fire(STR_G_STORAGE_HOLD_MOVE);
  save("/tmp/sim_storage_fail_unsure.ppm");
  must_show("storage unsure", tr(STR_G_STORAGE_UNSURE_T));
  tap_str(STR_C_OK, 3, 8);     // OK -> Settings, still FLASH

  // STORAGE NOT CHANGED with a sealed copy the rollback could not remove.
  s_sim_move_rc = WSEED_ERR_ROLLBACK;
  def_go(2, 1);
  set_row(1);                                        // SD CARD
  slide_fire(STR_G_STORAGE_HOLD_MOVE);
  save("/tmp/sim_storage_fail_left.ppm");
  must_show("storage left", tr(STR_G_STORAGE_FAIL_T));
  tap_str(STR_C_OK, 3, 8);     // OK -> Settings, still FLASH
  must_show("storage still unchanged", tr(STR_W_KEEP_BTN));

  // STORAGE CHANGED WITH WARNING: the card is verified and published, and the
  // old copy could not be removed. Two copies, never zero -- which is why this
  // is amber and not the red above, and why it must never say "not changed".
  s_sim_move_rc = WSEED_ERR_CLEANUP;
  def_go(2, 1);
  set_row(1);                                        // SD CARD
  slide_fire(STR_G_STORAGE_HOLD_MOVE);
  save("/tmp/sim_storage_cleanup.ppm");
  must_show("storage cleanup", tr(STR_G_STORAGE_CLEANUP_T));
  tap_str(STR_C_OK, 3, 8);     // OK -> Settings, now on SD
  // ...and back to FLASH, which is what the rest of the walk is written for.
  def_go(2, 1);
  set_row(0);                                        // FLASH
  slide_fire(STR_G_STORAGE_HOLD_MOVE);
  tap_str(STR_C_OK, 3, 8);
  must_show("storage restored", tr(STR_W_KEEP_BTN));

  // CANCEL on the confirmation. It lands back on the CHOOSER, not on
  // SETTINGS: the owner was picking a destination, changing their mind about
  // one of the three is not changing their mind about the question.
  def_go(2, 1);
  set_row(2);                                        // AMNESIC -> confirmation
  save("/tmp/sim_storage_confirm_amnesic.ppm");
  tap_str(STR_C_CANCEL, 3, 8);
  save("/tmp/sim_storage_choose_back.ppm");          // the chooser again
  // Not the title: "STORAGE" is the English value of more than one key, so it
  // passes on whichever screen happens to show either. The AMNESIC sub line
  // exists on this screen and nowhere else.
  must_show("storage cancel", tr(STR_I_STORE_AMN_SUB));
  tap_str(STR_C_BACK, 3, 8);
  must_show("storage unmoved", tr(STR_W_KEEP_BTN));

  // NO UNDO is a whole tab now: one card, its reason in full, and one button.
  // The paper has not been verified yet at this point in the walk, so the
  // confirmation behind the button carries its amber qualifier -- the branch
  // that goes unreachable once step 9 has verified.
  set_tab(SET_NOUNDO);
  // By its label on every board. A fixed y found the action where the English
  // card puts it, and the 7in's CJK card sets it lower: the tap landed on the
  // card, CANCEL was never on screen, and the rest of the zh-CN walk
  // photographed the wrong screens.
  tap_str(STR_I_ERASE_BTN, 3, 8);                   // ERASE SEED WORDS
  save("/tmp/sim_endwords_unchecked.ppm");          // amber "paper never checked"
  tap_str(STR_C_CANCEL, 3, 8);   // CANCEL -> Settings, NO UNDO tab: a gate's
                                 // exit names the refusal, not the direction

  // PERSIST: the marks this signer keeps between sessions. Two states, so the
  // chip IS the switch -- one tap flips it and applies it. The sub line under
  // the label follows the state, which is where the erase is stated: it is on
  // screen before the tap rather than inside a list the tap has to open.
  set_tab(SET_SIGNER);
  save("/tmp/sim_settings_hist_on.ppm");             // ENABLED, "settings and..."
  def_go(3, 2);                                      // flip -> DISABLED, applied
  save("/tmp/sim_settings_hist_off.ppm");            // the value and the sub flipped
  must_show("persist off", tr(STR_G_HIST_OFF_BTN));
  must_show("persist off sub", tr(STR_I_POP_NOTHING));
  def_go(3, 2);                                      // flip back -> ENABLED
  must_show("persist on", tr(STR_G_HIST_ON_BTN));

  // ...and the state where the switch has nothing to switch. AMNESIC keeps
  // nothing by contract, so the cycle becomes the page's one in-place
  // definition: the reason opens where the switch would be, instead of a
  // dead INERT row. Forced through the seam, because reaching it by tapping
  // means migrating the words and every stop after this one stands on where
  // they are.
  {
    int was = s_sim_mode;
    s_sim_mode = WSEED_MODE_AMNESIC;
    kiss_settings_sim_reopen();
    pump(8);
    save("/tmp/sim_settings_persist_dead.ppm");      // UNAVAILABLE, in ink
    must_show("persist dead", tr(STR_I_PERSIST_DEAD_VAL));
    def_row(3, 2); pump(30);                         // the definition opens in place
    save("/tmp/sim_settings_persist_why.ppm");       // the reason, ghosts above and below
    must_show("persist dead reason", tr(STR_I_PERSIST_DEAD_PLAIN));
    s_sim_mode = was;
    kiss_settings_sim_reopen();
    pump(8);
  }

  // RECOVERY WORDS now belongs to Settings. Verify the paper copy, return to
  // Settings, then separately exercise the sensitive word reveal.
  //
  // TWO rows on this tab now: the definition that sat under them said what
  // the "?" beside SEED WORDS opens, so it went. def_row(2, ...) from here.
  set_tab(SET_BACKUP);
  def_row(2, 0);                                    // Recovery words -> warning
  save("/tmp/sim_words_warn.ppm");                  // PAPER: show, check, note
  // The other group, captured HERE and not down in the KEF section: by then
  // the 24-word block has swapped the stored mnemonic out and back, and the
  // page has no fingerprint to frame -- so the stop would photograph a state
  // no owner reaches, with the band under the rows empty for a reason that is
  // an artefact of the walk.
  // The two-tab deck, crossed by stroke in both directions: the words page
  // joined the swipe idiom with the others and no other stop swipes it.
  for (int i = 0; i <= 8; i++) { touch(500 - i * 14, 250); pump(3); }
  release(); pump(50);                             // swipe -> ENCRYPTED
  // The needles are the two ROW NAMES, one per tab. They used to be the group
  // note and the SHOW THEM sub, which were the two strings this pass removed
  // -- a needle pointed at copy is a needle that dies when the copy is cut,
  // and a swipe test that cannot fail is a swipe test that proves nothing.
  must_show("words/swipe to encrypted", tr(STR_I_PPK_ROW_SUB));
  save("/tmp/sim_words_enc.ppm");                  // what it holds, and whose
  for (int i = 0; i <= 8; i++) { touch(300 + i * 14, 250); pump(3); }
  release(); pump(50);                             // swipe back -> PAPER
  // By the ABSENCE of the other tab's row name, not the presence of this
  // one. CHECK MY COPY and VERIFY BACKUP are one string in Polish -- the row
  // and the title of the screen it opens, which is fair in Polish and fatal
  // to a needle. The PASSPHRASE row's sub (this session has a passphrase, so
  // that row stands where CONTENTS does without one) belongs to the tab we just
  // left, so its going is what the swipe has to prove. It can still fail: the
  // must_show above put it on screen two lines ago.
  must_not_show("words/swipe back to paper", tr(STR_I_PPK_ROW_SUB));
  // VERIFY MY COPY: type the stored dev mnemonic (11x abandon + about).
  // 'abandon' = 'a','b' -> suggestion[0]; 'about' = 'a','b','o' -> suggestion[0].
  words_row(0);                         // Check my copy -> intro
  save("/tmp/sim_verify_intro.ppm");
  tap_str(STR_W_TYPE_MY_WORDS, 3, 6);     // TYPE MY WORDS -> keypad
  save("/tmp/sim_verify_entry.ppm");
  for (int i = 0; i < 12; i++) {                    // all 'abandon' -> word 12 wrong
    touch(44, 314); pump(3); release(); pump(3);    // a
    touch(450, 374); pump(3); release(); pump(3);   // b -> "ab"
    touch(55, 182); pump(3); release(); pump(3);   // accept "abandon"
  }
  pump(4);
  save("/tmp/sim_verify_mismatch.ppm");             // "word #12 does not match"
  tap_str(STR_W_TYPE_AGAIN_BTN, 3, 6);     // TYPE AGAIN -> keypad
  for (int i = 0; i < 11; i++) {                    // 11x abandon
    touch(44, 314); pump(3); release(); pump(3);
    touch(450, 374); pump(3); release(); pump(3);
    touch(55, 182); pump(3); release(); pump(3);
  }
  touch(44, 314); pump(3); release(); pump(3);      // a
  touch(450, 374); pump(3); release(); pump(3);     // b
  touch(664, 254); pump(3); release(); pump(3);     // o -> "abo"
  touch(55, 182); pump(3); release(); pump(6);     // accept "about" -> the words match
  // THE SECOND LEG. The words are half a backup on a wallet with a
  // passphrase, so the check asks for it fresh and it has to rederive the
  // fingerprint this screen is about to print. The session opened with nine
  // a's (kiss_session_open, above), and the sim's fingerprint is a function of
  // the passphrase exactly as the device's is -- so the same nine keys are the
  // right answer here and anything else is not.
  save("/tmp/sim_verify_pass.ppm");                 // TYPE THE EXACT PASSPHRASE
  must_show("verify/passphrase leg", tr(STR_L_VERIFY_PASS));
  touch(46, 278); pump(3); release(); pump(3);      // one 'a': the wrong answer
  touch(725, 430); pump(3); release(); pump(8);     // OK -> refused, keyboard stays
  save("/tmp/sim_verify_pass_bad.ppm");             // THAT OPENS DIFFERENT KEYS
  must_show("verify/wrong passphrase is refused", tr(STR_L_BACKUP_PASS_BAD));
  // The refusal WIPES what was typed, so this is nine from empty, not eight
  // more on top of one.
  for (int i = 0; i < 9; i++) {
    touch(46, 278); pump(3); release(); pump(3);
  }
  touch(725, 430); pump(3); release(); pump(8);     // OK -> FULL BACKUP VERIFIED
  save("/tmp/sim_verify_ok.ppm");
  must_show("verify/full backup", tr(STR_L_BACKUP_VERIFIED));
  // The same screen with NO fingerprint to show -- the twin of the guard that
  // let 00000000 onto the warning screen, and the branch this one has always
  // taken the other side of. It is not a colour swap: with no fingerprint the
  // body gets 190px of height instead of 58 and the two labels below it go, so
  // this is a layout no gate has ever measured. kiss_ui_forget_fp is the same
  // call locking performs, so the state is a real one and not a test fiction.
  tap_str(STR_C_DONE, 3, 6);     // DONE -> Settings
  // The check, asked for again, with the seed words out of reach (an SD
  // wallet whose card has gone). Nothing was typed, so nothing may be
  // verified: the answer the CALLER reads, inside its own return, must not
  // be the one just above. Read there and not after, because that is when
  // Settings decides whether to mark the paper.
  {
    s_sim_load_fail = 1;
    s_sim_nsv_called = 0;
    kiss_setup_open_verify(lv_screen_active(), sim_no_seed_verify_done, true,
                           true);
    pump(4);
    if (!s_sim_nsv_called) {
      printf("FAIL: verify/no seed: the caller was never answered\n");
      g_walk_fails++;
    } else if (s_sim_nsv_ok || s_sim_nsv_full) {
      printf("FAIL: verify/no seed: the caller was handed an earlier check's success\n");
      g_walk_fails++;
    }
    if (kiss_setup_active()) {
      printf("FAIL: verify/no seed: a check opened with nothing to check\n");
      g_walk_fails++;
      extern void kiss_setup_close_for_test(void);
      kiss_setup_close_for_test();
      pump(4);
    }
    if (kiss_setup_verify_succeeded() || kiss_setup_verify_full()) {
      printf("FAIL: verify/no seed: an earlier check's success was handed back\n");
      g_walk_fails++;
    }
  }
  // The paper of ANOTHER wallet. The keys open with no passphrase are one
  // seed, and the card hands over an older wallet file this signer sealed
  // (an SD to SD replacement keeps the sealing key). Its paper matches that
  // file word for word, and that must not mark the open keys' paper checked.
  {
    uint8_t held_fp[4], other_fp[4] = { 0x5A, 0x1E, 0x0F, 0x11 };
    char held_seed[sizeof s_sim_seed];
    memcpy(held_seed, s_sim_seed, sizeof held_seed);
    kiss_ui_last_fp(held_fp);
    snprintf(s_sim_seed, sizeof s_sim_seed, "%s",
             "zoo zoo zoo zoo zoo zoo zoo zoo zoo zoo zoo wrong");
    kiss_session_open("");                          // the open keys: no passphrase
    memcpy(s_sim_seed, held_seed, sizeof s_sim_seed);   // the card's older file
    kiss_ui_set_last_fp(other_fp);
    if (kiss_backup_checked(other_fp)) {
      printf("FAIL: verify/other seed words: the fixture is already marked\n");
      g_walk_fails++;
    }
    set_tab(SET_BACKUP);
    def_row(2, 0);                                  // Recovery words
    words_row(0);                                   // Check my copy -> intro
    tap_str(STR_W_TYPE_MY_WORDS, 3, 6);             // TYPE MY WORDS -> keypad
    for (int i = 0; i < 11; i++) {                  // the older file's words
      touch(44, 314); pump(3); release(); pump(3);
      touch(450, 374); pump(3); release(); pump(3);
      touch(55, 182); pump(3); release(); pump(3);
    }
    touch(44, 314); pump(3); release(); pump(3);    // a
    touch(450, 374); pump(3); release(); pump(3);   // b
    touch(664, 254); pump(3); release(); pump(3);   // o
    touch(55, 182); pump(3); release(); pump(6);    // accept "about"
    save("/tmp/sim_verify_other_seed.ppm");
    must_not_show("verify/other seed words are not verified",
                  tr(STR_L_BACKUP_VERIFIED));
    must_show("verify/other seed words do not match", tr(STR_W_VBAD_T));
    tap_str(STR_C_DONE, 3, 6);                      // DONE -> Settings
    if (kiss_backup_checked(other_fp)) {
      printf("FAIL: verify/other seed words: its paper marked the open keys\n");
      g_walk_fails++;
    }
    kiss_session_open("aaaaaaaaa");                 // back to the nine
    kiss_ui_set_last_fp(held_fp);
  }
  // The right paper, but the fingerprint the screens show is not the open
  // keys' (login previewed one card read and opened another). The check
  // compares the typed words with the open key, so the open key is what it
  // may print and mark, never the cached copy.
  //
  // Twice: first with the two ids apart (no id printed, nothing marked), then
  // with them agreeing (the live id printed and marked), so the stop fails
  // whichever way the rule breaks.
  {
    uint8_t held_fp[4], live_fp[4] = {0};
    uint8_t shown_fp[4] = { 0x5A, 0x1E, 0x0F, 0x12 };
    char live_hex[16];
    kiss_ui_last_fp(held_fp);
    kiss_session_open("");                          // these words, no passphrase
    (void)kiss_session_fingerprint(live_fp);
    snprintf(live_hex, sizeof live_hex, "%02X%02X%02X%02X",
             live_fp[0], live_fp[1], live_fp[2], live_fp[3]);
    if (kiss_backup_checked(shown_fp) || kiss_backup_checked(live_fp)) {
      printf("FAIL: verify/cached id: the fixture is already marked\n");
      g_walk_fails++;
    }
    for (int agree = 0; agree < 2; agree++) {
      kiss_ui_set_last_fp(agree ? live_fp : shown_fp);
      set_tab(SET_BACKUP);
      def_row(2, 0);                                // Recovery words
      words_row(0);                                 // Check my copy -> intro
      tap_str(STR_W_TYPE_MY_WORDS, 3, 6);           // TYPE MY WORDS -> keypad
      for (int i = 0; i < 11; i++) {                // the open keys' words
        touch(44, 314); pump(3); release(); pump(3);
        touch(450, 374); pump(3); release(); pump(3);
        touch(55, 182); pump(3); release(); pump(3);
      }
      touch(44, 314); pump(3); release(); pump(3);  // a
      touch(450, 374); pump(3); release(); pump(3); // b
      touch(664, 254); pump(3); release(); pump(3); // o
      touch(55, 182); pump(3); release(); pump(6);  // accept "about"
      must_show("verify/cached id: the words verify",
                tr(STR_L_BACKUP_VERIFIED));
      if (agree) {
        must_show("verify/cached id: the live id is printed", live_hex);
      } else {
        must_not_show("verify/cached id: no id is printed", tr(STR_L_FP_CAP));
        must_not_show("verify/cached id: the cached id is not printed",
                      "5A1E0F12");
      }
      tap_str(STR_C_DONE, 3, 6);                    // DONE -> Settings
      if (!agree && (kiss_backup_checked(shown_fp) ||
                     kiss_backup_checked(live_fp))) {
        printf("FAIL: verify/cached id: marked while the ids disagree\n");
        g_walk_fails++;
      }
      if (agree && !kiss_backup_checked(live_fp)) {
        printf("FAIL: verify/cached id: the checked live id was not marked\n");
        g_walk_fails++;
      }
    }
    kiss_session_open("aaaaaaaaa");                 // back to the nine
    kiss_ui_set_last_fp(held_fp);
  }
  // HELD, and put back below. kiss_ui_forget_fp() is a real state and the two
  // frames under it are worth having -- but it was never undone, so every
  // screen the walk opened after this one ran with NO KEYS OPEN, for the life
  // of this file. That is roughly 120 stops, in 21 locales, and none of the
  // gates could say a word: a screen whose identity is absent still renders,
  // still fits and still does not overlap. What it does not do is BRANCH the
  // way it would on a device somebody had unlocked.
  //
  // It was already visible in this file's own captions. sim_home_signet is
  // annotated "badge reads SIGNET, not TESTNET" and there is no badge in the
  // frame, because kiss_home_refresh() reads a session that is not open. The
  // caption described the intent and the frame recorded the bug, and the two
  // sat next to each other.
  uint8_t held_fp[4];
  kiss_ui_last_fp(held_fp);
  kiss_ui_forget_fp();
  set_tab(SET_BACKUP);
  def_row(2, 0);                                    // Recovery words
  words_row(0);                      // Check my copy -> intro
  tap_str(STR_W_TYPE_MY_WORDS, 3, 6);   // TYPE MY WORDS -> keypad again
  for (int i = 0; i < 11; i++) {                    // 11x abandon, as above
    touch(44, 314); pump(3); release(); pump(3);
    touch(450, 374); pump(3); release(); pump(3);
    touch(55, 182); pump(3); release(); pump(3);
  }
  touch(44, 314); pump(3); release(); pump(3);      // a
  touch(450, 374); pump(3); release(); pump(3);     // b
  touch(664, 254); pump(3); release(); pump(3);     // o
  // NO PASSPHRASE LEG on this one, and that is the point of the state: with
  // no fingerprint held there is nothing for a passphrase to rederive, so the
  // check does not ask for one. Straight to the verdict, which keeps the
  // subtitle admitting the passphrase was not part of it.
  touch(55, 182); pump(3); release(); pump(6);     // accept -> VERIFIED, no fp
  save("/tmp/sim_verify_ok_nofp.ppm");              // tall body, no code below
  tap_str(STR_C_DONE, 3, 6);     // DONE -> Settings
  // The backup group with NO FINGERPRINT, which is what kiss_ui_forget_fp
  // above leaves behind: the check ran, but there was no id to record it
  // against, so the row stays amber. The name is historical -- it was added
  // expecting the green state and never looked at.
  //
  // It is the one frame that proves kiss_fp_card's guard. An all-zero
  // fingerprint is the absence of an id, and this band used to frame
  // "00000000" under a caption reading THE ID OF YOUR KEYS -- a code that
  // looks real and gets copied onto paper. The band is empty here now.
  set_tab(SET_BACKUP);
  save("/tmp/sim_settings_checked.ppm");            // amber row, and no id card

  // ...and the keys are open again. The two frames above are the whole reason
  // the id was dropped; everything after this is a signer somebody is holding.
  kiss_ui_set_last_fp(held_fp);

  set_tab(SET_BACKUP);
  def_row(2, 0);                                    // Recovery words -> warning again
  words_row(1);                        // Show the words -> the WT_WARN gate
  save("/tmp/sim_words_gate.ppm");                  // eye mark, the two captions
  must_show("words gate", tr(STR_W_SHOW_SENT));
  // a tap is NOT enough here either
  tap_str(STR_W_HOLD_SHOW, 2, 4);
  save("/tmp/sim_words_gate_noop.ppm");             // still the gate
  slide_at(208, 430, 340); release(); pump(10);     // the full slide -> the grid
  save("/tmp/sim_words.ppm");                       // 3x4, dim numbers, WARN band
  // The code under the seed words is theirs alone (73C5DA0A in the sim),
  // never the open session's passphrase code.
  // find_label_text: must_show passes on half a needle, so wrong digits
  // after "UNDER THEM: " would slip by.
  if (!find_label_text(lv_screen_active(), "UNDER THEM: 73C5DA0A")) {
    printf("FAIL: words/the paper's code is the seed words alone\n");
    g_walk_fails++;
  }
  // Leaving must zero the words in the grid's own label memory before LVGL
  // frees it: DONE is sent straight to its button, and the label is read
  // before the async delete has run.
  {
    char w1[16];
    int n = 0;
    while (s_sim_seed[n] && s_sim_seed[n] != ' ' && n < 15) { w1[n] = s_sim_seed[n]; n++; }
    w1[n] = 0;
    lv_obj_t *wl = find_label_obj_exact(lv_screen_active(), w1);
    char *t = wl ? lv_label_get_text(wl) : NULL;
    size_t tl = t ? strlen(t) : 0;
    lv_obj_t *done = act_for(STR_C_DONE, "words done");
    if (done) lv_obj_send_event(done, LV_EVENT_CLICKED, NULL);
    int clean = done && tl > 0;
    for (size_t i = 0; clean && i < tl; i++) if (t[i]) clean = 0;
    if (!clean) {
      printf("FAIL: words/DONE left the first word in its label\n");
      g_walk_fails++;
    }
    pump(10);
  }

  // A 24-word seed is the only case that paginates, and 12-word wallets are
  // what the rest of this walk uses -- so swap the stored mnemonic directly
  // (same file, same statics) rather than typing 24 words through the keypad.
  // Forward only: the grid has no page-back and no early DONE -- leaving is
  // a decision and it happens on the last sheet.
  {
    char save_seed[sizeof s_sim_seed];
    snprintf(save_seed, sizeof save_seed, "%s", s_sim_seed);
    size_t o = 0;
    for (int i = 0; i < 24; i++)
      o += (size_t)snprintf(s_sim_seed + o, sizeof s_sim_seed - o,
                            "%s%s", i ? " " : "", SIM_WORDS[i]);
    set_tab(SET_BACKUP);
    def_row(2, 0);                                  // Recovery words -> warning
    words_row(1);                      // Show the words -> the gate
    slide_at(208, 430, 340); release(); pump(10);   // slide through
    save("/tmp/sim_words24_p1.ppm");                // 1-12, one lit sheet dot
    tap_str(STR_R_NEXT, 3, 6);   // NEXT
    save("/tmp/sim_words24_p2.ppm");                // 13-24, DONE appears
    tap_str(STR_C_DONE, 3, 6);   // DONE -> Settings
    snprintf(s_sim_seed, sizeof s_sim_seed, "%s", save_seed);
  }

  // ENCRYPTED BACKUP: the backup page's other row. Consent screen, the
  // borrowed keyboard in create mode ("kef" is deliberately weak, so the
  // reworded weak card gets a frame), type twice, then the locked QR with
  // the fingerprint on it, and the card write's verdict chip.
  set_tab(SET_BACKUP);
  def_row(2, 0);                                    // Recovery words -> backup page
  words_tab(WORDS_ENC);                            // the group, not a wedged row
  words_row(0);                                    // Encrypted backup -> consent
  save("/tmp/sim_kef_warn.ppm");                    // the PASSPHRASE wording
  must_show("kef/with passphrase", tr(STR_I_KEF_F1_V));

  // The same screen for an owner with no passphrase, where the words alone
  // ARE the keys: the chip, the subtitle and the first claim all say so, and
  // the sentence about what is missing has nothing to warn about. Forced the
  // way the MADE record's three sources are, because reaching it honestly
  // would mean a second login and every stop after this one stands on the
  // session that is already open.
  //
  // Without this the branch is BUILT AND NEVER CAPTURED, which is the state
  // check_screen_coverage.py exists to name -- except that it counts screens
  // and this is a branch inside one, so nothing would have said a word.
  kiss_session_open("");                            // decoy: no passphrase
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> the backup page
  words_tab(WORDS_ENC);
  words_row(0);                                    // Encrypted backup again
  save("/tmp/sim_kef_warn_nopass.ppm");             // YOUR KEYS, and no caveat
  // The fact VALUE, not its caption: "WHAT OPENS IT" is the caption on more
  // than one screen, and the value is what differs between the two variants
  // of this one.
  must_show("kef/no passphrase", tr(STR_I_KEF_F1_V_NP));
  // The pp variant's own value, which is the string that would be on screen
  // if the caveat had leaked into a session that has no passphrase. It used
  // to be a heading from a block that no longer exists -- a needle pointed at
  // a string nothing draws cannot fail.
  must_not_show("kef/no passphrase says nothing about one",
                tr(STR_I_KEF_F1_V));
  kiss_session_open("aaaaaaaaa");                   // back to the truth: the
                                                    // nine the walk logs in with
  tap_str(STR_C_BACK, 3, 8);
  words_tab(WORDS_ENC);
  words_row(0);

  slide_fire(STR_I_KEF_MAKE_BTN);                   // slide CHOOSE A PASSWORD
  save("/tmp/sim_kef_pass.ppm");                    // CREATE A BACKUP PASSWORD
  must_show("kef/create says it is not the passphrase",
            tr(STR_L_KEF_OPEN_PROMPT));
  touch(664, 278); pump(3); release(); pump(3);     // k
  touch(201, 202); pump(3); release(); pump(3);     // e
  touch(312, 278); pump(3); release(); pump(3);     // f
  touch(725, 430); pump(3); release(); pump(6);     // OK -> WEAK PASSWORD card
  save("/tmp/sim_kef_weak.ppm");
  must_not_show("kef weak card offers no way past", tr(STR_L_USE_ANYWAY));
  touch(400, 372); pump(3); release(); pump(6);     // GO BACK -> keyboard, "kef" intact
  // Six more, to nine: a backup password faces unlimited offline guessing, so
  // this card refuses like the passphrase one and the way past is a longer one.
  for (int i = 0; i < 2; i++) {
    touch(664, 278); pump(3); release(); pump(3);   // k
    touch(201, 202); pump(3); release(); pump(3);   // e
    touch(312, 278); pump(3); release(); pump(3);   // f
  }
  touch(725, 430); pump(3); release(); pump(6);     // OK -> TYPE AGAIN
  save("/tmp/sim_kef_again.ppm");
  for (int i = 0; i < 3; i++) {
    touch(664, 278); pump(3); release(); pump(3);   // k
    touch(201, 202); pump(3); release(); pump(3);   // e
    touch(312, 278); pump(3); release(); pump(3);   // f
  }
  touch(725, 430); pump(3); release(); pump(8);     // OK -> seal -> the locked QR
  save("/tmp/sim_kef_qr.ppm");
  must_show("kef envelope id", "73C5DA0A");
  tap_str(STR_I_KEF_SD_BTN, 3, 8);                  // SAVE TO SD CARD -> chip
  save("/tmp/sim_kef_sd.ppm");
  must_show("kef sd verdict", tr(STR_S_SAVED_NOTE));
  tap_str(STR_C_DONE, 3, 8);                        // DONE -> the backup page

  // One or the other. These keys use a passphrase, so the group has a row
  // for each secret, and the seed words were encrypted a moment ago: asking
  // for the passphrase now stops once and offers the switch.
  words_tab(WORDS_ENC);
  save("/tmp/sim_enc_rows.ppm");
  must_show("enc/the rule between the two rows", tr(STR_I_LOCK_ONE_NOTE));
  must_show("enc/the passphrase row", tr(STR_I_PPK_ROW_SUB));
  words_row(1);                                     // PASSPHRASE -> the stop
  save("/tmp/sim_lock_stop.ppm");
  must_show("lock stop/says one or the other",
            tr(STR_I_LOCK_STOP_HEAD));
  must_show("lock stop/on the way to the passphrase QR", tr(STR_I_PPK_T));
  tap_str(STR_C_BACK, 3, 8);                        // BACK changes nothing
  words_tab(WORDS_ENC);
  words_row(1);
  slide_fire(STR_I_LOCK_SWITCH_BTN);                // SWITCH -> the explainer
  save("/tmp/sim_ppk_warn.ppm");
  must_show("ppk/passphrase only", tr(STR_I_PPK_F1_V));
  slide_fire(STR_I_KEF_MAKE_BTN);                   // -> type the passphrase
  save("/tmp/sim_ppk_verify.ppm");
  // A passphrase that opens other keys is refused here, so a typo can never
  // be encrypted into the QR.
  touch(664, 278); pump(3); release(); pump(3);     // k
  touch(725, 430); pump(3); release(); pump(6);     // OK -> refused
  save("/tmp/sim_ppk_verify_bad.ppm");
  must_show("ppk/a wrong passphrase is refused", tr(STR_L_BACKUP_PASS_BAD));
  type_pass9();                                     // the session's own
  touch(725, 430); pump(3); release(); pump(8);     // OK -> the QR's password
  save("/tmp/sim_ppk_pass.ppm");
  for (int i = 0; i < 3; i++) {
    touch(664, 278); pump(3); release(); pump(3);   // k
    touch(201, 202); pump(3); release(); pump(3);   // e
    touch(312, 278); pump(3); release(); pump(3);   // f
  }
  touch(725, 430); pump(3); release(); pump(6);     // OK -> TYPE AGAIN
  for (int i = 0; i < 3; i++) {
    touch(664, 278); pump(3); release(); pump(3);   // k
    touch(201, 202); pump(3); release(); pump(3);   // e
    touch(312, 278); pump(3); release(); pump(3);   // f
  }
  touch(725, 430); pump(3); release(); pump(8);     // OK -> seal -> the QR
  save("/tmp/sim_ppk_qr.ppm");
  must_show("ppk/the QR screen", tr(STR_I_PPK_T));
  // Its label is the SEED's fingerprint, the one the seed backup carries, and
  // not the fingerprint of the keys the passphrase opens.
  must_show("ppk/the label names the seed, not the passphrase keys",
            "73C5DA0A");
  tap_str(STR_C_DONE, 3, 8);                        // DONE -> the backup page
  // ...and the record moved with it: the seed words are the second one now.
  words_tab(WORDS_ENC);
  words_row(0);                                     // SEED WORDS -> the stop
  save("/tmp/sim_lock_stop_seed.ppm");
  must_show("lock stop/the record moved on the switch",
            tr(STR_I_LOCK_STOP_HEAD));
  must_not_show("lock stop/this one is on the way to the seed backup",
                tr(STR_I_PPK_T));
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> the backup page

  // The idle lock takes a borrowed keyboard with it. The passphrase has been
  // checked and is waiting to be sealed, the QR's password is half typed, and
  // nobody touches the signer for two minutes: the session closes, and so
  // must the keyboard. Left standing over the locked signer, its CANCEL
  // reopened the backup screens with nobody logged in.
  words_tab(WORDS_ENC);
  words_row(1);                                     // PASSPHRASE: its own record, no stop
  slide_fire(STR_I_KEF_MAKE_BTN);                   // -> type the passphrase
  type_pass9();
  touch(725, 430); pump(3); release(); pump(8);     // OK -> the QR's password
  touch(664, 278); pump(3); release(); pump(3);     // k
  if (!kiss_ui_active()) {
    printf("FAIL: idle/borrowed: the QR password keyboard is not up\n");
    g_walk_fails++;
  }
  pump(8200);                                       // 131s > 120s, untouched
  save("/tmp/sim_ppk_idle_lock.ppm");               // the game menu, nothing over it
  if (kiss_ui_active()) {
    printf("FAIL: idle/borrowed: the lock left the borrowed keyboard up\n");
    g_walk_fails++;
    touch(200, 430); pump(3); release(); pump(8);   // CANCEL, so the walk goes on
  }
  if (kiss_info_active() || kiss_settings_active()) {
    printf("FAIL: idle/borrowed: a backup screen is open on a locked signer\n");
    g_walk_fails++;
  }
  must_not_show("idle/borrowed: no backup screen after the lock",
                tr(STR_I_PPK_T));
  // Back in, the way an owner comes back: the cover word, the passphrase.
  touch(6, 470); pump(2); release(); pump(6);
  pump(200);
  draw_owner_word();
  // The ordinary login, with the QR that was just being made: scanned, and
  // left. The two minute wipe takes the envelope; the caption must go with
  // it, or whoever comes back types the QR's password where a passphrase is
  // wanted and opens other keys.
  {
    uint8_t fx[64];
    size_t h = kef_emit_header(fx, sizeof fx, (const uint8_t *)"pp", 2,
                               KEF_VERSION_AES_GCM, KEF_ITER_STORED);
    for (int i = 0; i < 32; i++) fx[h + i] = (uint8_t)(0x3c ^ i);
    touch(596, 38); pump(3); release(); pump(6);    // SCAN
    tap_str(STR_L_SCAN_GO, 3, 6);
    kiss_scan_inject((const char *)fx, h + 32); pump(6);
    // The caption, not the grey prompt in the field: the prompt follows the
    // field and went back on its own; the caption above it stayed.
    must_show_exact("login kef/asks the QR password", tr(STR_L_KEF_PASS_OPEN));
    pump(8200);                                     // 131s > 120s, untouched
    must_not_show("login kef/the wipe takes the QR password caption",
                  tr(STR_L_KEF_PASS_OPEN));
    must_show("login kef/and the field asks for the passphrase",
              tr(STR_L_TYPE_PROMPT));
    must_show_exact("login kef/under the login's own caption",
                    tr(STR_L_PASSPHRASE_CAP));
  }
  type_pass9();
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 12);                // TAP TO OPEN -> home
  pump(120);

  // The same lock, under the two other flows a session opens that end in a
  // return to Settings. Both used to outlive it: the wizard and the keyboard
  // stayed on the glass over the locked signer, and finishing or cancelling
  // them reopened Settings, one row away from the seed words, with nobody
  // logged in.
  //
  // The backup rehearsal from Settings first, at its passphrase leg: the words
  // matched, the keyboard is asking for the passphrase, and the wizard under
  // it holds the way back to the seed words page.
  touch(670, 240); pump(3); release(); pump(8);     // Settings tile
  set_tab(SET_BACKUP);
  def_row(2, 0);                                    // Recovery words -> backup page
  words_tab(WORDS_PAPER);                           // the page reopens on the last tab
  words_row(0);                                     // Check my copy -> intro
  tap_str(STR_W_TYPE_MY_WORDS, 3, 6);               // TYPE MY WORDS -> keypad
  for (int i = 0; i < 11; i++) {                    // 11x abandon
    touch(44, 314); pump(3); release(); pump(3);
    touch(450, 374); pump(3); release(); pump(3);
    touch(55, 182); pump(3); release(); pump(3);
  }
  touch(44, 314); pump(3); release(); pump(3);      // a
  touch(450, 374); pump(3); release(); pump(3);     // b
  touch(664, 254); pump(3); release(); pump(3);     // o -> "abo"
  touch(55, 182); pump(3); release(); pump(6);      // accept "about" -> the words match
  must_show("idle/rehearsal: at the passphrase leg", tr(STR_L_VERIFY_PASS));
  pump(8200);                                       // 131s > 120s, untouched
  if (kiss_ui_active()) {
    printf("FAIL: idle/rehearsal: the lock left the keyboard up\n");
    g_walk_fails++;
  }
  if (kiss_setup_active()) {
    printf("FAIL: idle/rehearsal: the lock left the rehearsal wizard up\n");
    g_walk_fails++;
    extern void kiss_setup_close_for_test(void);
    kiss_setup_close_for_test();
    pump(8);
  }
  if (kiss_info_active() || kiss_settings_active()) {
    printf("FAIL: idle/rehearsal: a backup screen is open on a locked signer\n");
    g_walk_fails++;
  }
  touch(6, 470); pump(2); release(); pump(6);
  pump(200);
  draw_owner_word();
  type_pass9();
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 12);                // TAP TO OPEN -> home
  pump(120);

  // The same check, abandoned earlier: three words typed and nobody comes
  // back. Typing seed words takes minutes, so the wizard holds the lock off,
  // and with nothing else on a clock the signer never locked at all, with
  // CANCEL one tap from the seed words page. Opened from Settings it now has
  // the five minutes the other wizards a session opens have.
  touch(670, 240); pump(3); release(); pump(8);     // Settings tile
  set_tab(SET_BACKUP);
  def_row(2, 0);                                    // Recovery words -> backup page
  words_tab(WORDS_PAPER);
  words_row(0);                                     // Check my copy -> intro
  tap_str(STR_W_TYPE_MY_WORDS, 3, 6);               // TYPE MY WORDS -> keypad
  for (int i = 0; i < 3; i++) {                     // 3x abandon
    touch(44, 314); pump(3); release(); pump(3);
    touch(450, 374); pump(3); release(); pump(3);
    touch(55, 182); pump(3); release(); pump(3);
  }
  if (!kiss_setup_active()) {
    printf("FAIL: idle/rehearsal words: the check is not up\n");
    g_walk_fails++;
  }
  pump(19200);                                      // 307s > 300s, untouched
  if (kiss_setup_active()) {
    printf("FAIL: idle/rehearsal words: the check held the signer unlocked\n");
    g_walk_fails++;
    extern void kiss_setup_close_for_test(void);
    kiss_setup_close_for_test();
    pump(8);
  }
  if (kiss_info_active() || kiss_settings_active()) {
    printf("FAIL: idle/rehearsal words: a backup screen is open on a locked signer\n");
    g_walk_fails++;
  }
  touch(6, 470); pump(2); release(); pump(6);
  pump(200);
  draw_owner_word();
  type_pass9();
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 12);                // TAP TO OPEN -> home
  pump(120);

  // ADD A PASSPHRASE, opened the way the ways in page opens it: the setup
  // keyboard, with Settings as its return. Taken as far as the warning its
  // SCAN button puts up, which is a screen of its own beside the keyboard.
  {
    extern void kiss_settings_sim_reopen(void);
    kiss_login_open_add_later(kiss_settings_sim_reopen);
    pump(20);
    if (!kiss_ui_active()) {
      printf("FAIL: idle/add-later: the passphrase screen is not up\n");
      g_walk_fails++;
    }
    tap_str(STR_L_PP_TYPE_IT, 3, 10);               // intro -> the keyboard
    touch(596, 38); pump(3); release(); pump(6);    // SCAN -> its warning
    must_show("idle/add-later: the scan warning is up", tr(STR_L_SCAN_WARN_T));
    // The same spot again, on the warning's own head. It must land on the
    // warning: it used to fall through to the SCAN key and stack a second
    // warning that nothing closed.
    touch(596, 38); pump(3); release(); pump(6);
    pump(8200);                                     // 131s > 120s, untouched
    must_not_show("idle/add-later: the scan warning went with the lock",
                  tr(STR_L_SCAN_WARN_T));
    if (kiss_ui_active()) {
      printf("FAIL: idle/add-later: the lock left the passphrase flow up\n");
      g_walk_fails++;
    }
    // ...and Settings itself answers nobody: whatever callback survives a
    // lock some other way, this door stays shut until a login.
    kiss_settings_sim_reopen();
    pump(8);
    if (kiss_settings_active()) {
      printf("FAIL: idle/add-later: Settings opened with nobody logged in\n");
      g_walk_fails++;
    }
    must_not_show("idle/add-later: no Settings on a locked signer",
                  tr(STR_I_TAB_BACKUP));
  }
  touch(6, 470); pump(2); release(); pump(6);
  pump(200);
  draw_owner_word();
  type_pass9();
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 12);                // TAP TO OPEN -> home
  pump(120);

  // ADD A PASSPHRASE taken to its end: the passphrase twice, the new keys
  // open, and the warning offers VERIFY FULL BACKUP. That check belongs to
  // the session too, and it used to be the one thing the lock left: its
  // typed words, and a comparison against the stored seed, on a locked
  // signer.
  {
    extern void kiss_settings_sim_reopen(void);
    kiss_login_open_add_later(kiss_settings_sim_reopen);
    pump(20);
    tap_str(STR_L_PP_TYPE_IT, 3, 10);               // intro -> the keyboard
    type_pass9();
    touch(725, 430); pump(3); release(); pump(6);   // OK -> TYPE IT AGAIN
    type_pass9();
    touch(725, 430); pump(3); release(); pump(25);  // OK -> fingerprint
    tap_str(STR_L_TAP_TO_OPEN, 3, 30);              // the new keys open -> warning
    tap_str(STR_L_VERIFY_FULL_BACKUP, 3, 6);        // warning -> the check
    tap_str(STR_W_TYPE_MY_WORDS, 3, 6);             // intro -> recovery keyboard
    for (int i = 0; i < 3; i++) {                   // 3x abandon
      touch(44, 314); pump(3); release(); pump(3);
      touch(450, 374); pump(3); release(); pump(3);
      touch(55, 182); pump(3); release(); pump(3);
    }
    if (!kiss_setup_active()) {
      printf("FAIL: idle/add-later check: the check is not up\n");
      g_walk_fails++;
    }
    pump(19200);                                    // 307s, untouched
    if (kiss_setup_active() || kiss_ui_active()) {
      printf("FAIL: idle/add-later check: the lock left the check up\n");
      g_walk_fails++;
      extern void kiss_setup_close_for_test(void);
      kiss_setup_close_for_test();
      pump(8);
    }
  }
  touch(6, 470); pump(2); release(); pump(6);
  pump(200);
  draw_owner_word();
  type_pass9();
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 12);                // TAP TO OPEN -> home
  pump(120);
  touch(670, 240); pump(3); release(); pump(8);     // Settings tile

  // FIRMWARE and LANGUAGE are rows on the DEVICE tab now, not header pills.
  // What this proves is the ROUTE: Settings tears itself down before handing
  // over, so a leak shows up as the firmware screen drawn on top of a live
  // settings page.
  set_tab(SET_DEVICE);
  def_row(3, 0);                                    // Firmware -> the update screen
  pump(FW_SETTLE);                                  // the body and the row arrive late
  save("/tmp/sim_settings_fw.ppm");                 // reached from settings, not directly
  // BACK by its label: a fixed x sized for the English word missed the
  // shorter, right aligned Japanese one on the 5in, and the rest of that
  // walk ran on the firmware screen.
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> settings
  save("/tmp/sim_settings_fw_back.ppm");            // one settings page, rebuilt

  // LANGUAGE lives on the action band now, its label the active language's
  // own name -- so it is on EVERY tab, and the picker behind it is unchanged.
  band_lang();                                      // -> the full screen picker
  save("/tmp/sim_lang_picker.ppm");                 // 23 locale choices, current selected
  {                                                 // re-pick the ACTIVE language so a
    int li = kiss_lang_pick_slot(i18n_get_lang()); // SIM_LANG walk stays in its locale
    // The cells are flag + word now, left aligned and content sized, so the
    // tap aims just inside the cell's head rather than a 248px box centre.
    // Hand copy of the grid in kiss_lang_picker_open(). The pitch is 48,
    // not 52: the 22nd locale needed an eighth row and 52 put it flush
    // with the panel edge. Both copies move together or the walk taps a
    // cell that is no longer there.
#if KISS_NARROW
    // The 3.5in grid has no heading: 156x31 cells from (6, 8), on the
    // board's own canvas. The same hand copy, of that branch.
    touch_at(6 + (li % 3) * 156 + 20, 8 + (li / 3) * 31 + 15);
#else
    touch(16 + (li % 3) * 260 + 20, 76 + (li / 3) * 48 + 20);
#endif
    pump(3); release(); pump(10);                   // settings rebuilt, same language
  }

  // ADDRESS TYPE advances under the finger. Oldest to newest, so from the
  // NATIVE default one tap lands on LEGACY and two more come back -- and the
  // "?" below is where all three are named at once, which is the job the list
  // was really doing.
  set_tab(SET_SIGNER);
  def_cycle(3, 1, 1);                               // NATIVE -> LEGACY
  save("/tmp/sim_settings_legacy.ppm");             // the row reads 1... / Legacy
  // The NAME, not the BIP number. The number left the row's sub for the card
  // behind the "?" beside it, which already named all three -- so the row was
  // holding the card's content in a lane that had to ellipsise to fit it.
  must_show("type legacy", tr(STR_S_TY_LEGACY));
  def_cycle(3, 1, 1);                               // -> NESTED
  save("/tmp/sim_settings_nested.ppm");             // 3..., the middle rung
  must_show("type nested", tr(STR_S_TY_NESTED));
  def_cycle(3, 1, 1);                               // -> back to NATIVE

  // The "?" after the address type VALUE, and the card behind it: what the
  // three names mean, which BIP each one is, and what it costs. CLOSE or a tap
  // outside dismisses; both ways out get walked. The chip sits 14 past the
  // whole prefix string (wt_def_row_help) -- "tb1…", ellipsis included,
  // since this leg of the walk is still on the sim's testnet default. Aiming
  // at a bare 3-glyph prefix lands on the value and CYCLES the row instead.
  //
  // ...and 14 past the CYCLE MARK after that. The loop left the pinned right
  // lane so a settings row that changes in place stops looking like the KEYS
  // row that opens a screen, and this is the one row carrying both -- so the
  // chip moved right by the mark's width and this tap has to follow it. Aiming
  // at where it used to be now lands on the loop and cycles the address type.
  {
    lv_point_t vs, ms;
    lv_text_get_size(&vs, "tb1\xE2\x80\xA6", wt_chrome28("tb1\xE2\x80\xA6"),
                     0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&ms, LV_SYMBOL_LOOP, wt_font23(), 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    touch_at(SX(48 + 238) + vs.x + SX(14) + ms.x + SX(10 + 15), SET_DEF_Y(3, 1));
    pump(3); release(); pump(8);
  }
  save("/tmp/sim_settings_bip.ppm");                // the card, over the scrim
  must_show("bip card", tr(STR_I_BIP_T));
  // Both notes in full: the card was 480 wide and off centre, and its note
  // lane ellipsised the middle option to "older apps accep...". This is the
  // assertion that says the widened card actually fixed it.
  must_show("bip note 49", tr(STR_I_BIP_49_NOTE));
  must_show("bip note 84", tr(STR_I_BIP_84_NOTE));
  // CLOSE, which was a bare label with no handler -- "CLOSE does not actually
  // work and one has to tap away from popup". Tapping the word must dismiss
  // the card on its own now, so the walk leaves this way and comes back to
  // leave by the scrim.
  tap_str(STR_I_BIP_CLOSE, 3, 8);
  must_not_show("bip card closed by CLOSE", tr(STR_I_BIP_T));
  {
    lv_point_t vs, ms;
    lv_text_get_size(&vs, "tb1\xE2\x80\xA6", wt_chrome28("tb1\xE2\x80\xA6"),
                     0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&ms, LV_SYMBOL_LOOP, wt_font23(), 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    touch_at(SX(48 + 238) + vs.x + SX(14) + ms.x + SX(10 + 15), SET_DEF_Y(3, 1));
    pump(3); release(); pump(8);
  }
  touch(60, 440); pump(3); release(); pump(8);      // scrim -> dismissed

  // THEME is the swatch and name in the chrome column now: what a theme pick
  // CHANGES is the page, so the page is its own preview, and the name beside
  // the swatch is what lets an owner say which one they are on. Enum order
  // MONO, GREEN, CYPHERPINK, ORANGE, so two taps reach pink and two more come
  // home -- and pink is the WIDEST name, which is the frame that says the
  // control and the title are not sharing a pixel. Tapped from DEVICE so the
  // frames show a def list moving.
  set_tab(SET_DEVICE);
  head_theme();                                     // -> GREEN, page and all
  save("/tmp/sim_settings_green.ppm");              // every mark on the page moved
  head_theme();                                     // -> CYPHERPINK
  save("/tmp/sim_settings_pink.ppm");               // accent recolors the chrome + title
  tap_str(STR_C_BACK, 3, 6);      // BACK, right corner -> home still pink
  save("/tmp/sim_home_pink.ppm");
  touch(670, 240); pump(3); release(); pump(6);     // Settings again
  set_tab(SET_DEVICE);
  head_theme(); head_theme();                       // ORANGE, then back to MONO

  // UPSIDE DOWN, the other control in that chrome column. Tapped BY ITS WORD
  // and not by a coordinate: the chip's box is fixed on both boards (it hangs
  // off the widest theme name, so the accent cannot move it), but a pixel tap
  // is what silently breaks, and this one goes through ctrl_for -- which also
  // proves the label is painting real ink rather than two placeholder boxes,
  // the exact failure a mono face would give it.
  //
  // WHAT THESE THREE FRAMES ARE AND ARE NOT. The picture turns, the layout
  // does not: the flip is applied after layout, so overlapcheck and fitcheck
  // measure the same tree at all three stops and neither can say whether the
  // device really turns over. The three device transforms are in board_*.c
  // and camera_spike.c, which this build does not compile. What the frames DO
  // settle is that the control exists, is reachable by its word in every
  // locale, that the value it sets reaches a repaint, and that a second tap
  // brings the page back: the middle frame is the first one read backwards,
  // pixel for pixel, apart from what was still animating between the two --
  // the tab strip's attention dots and this chip's own tap feedback.
  save("/tmp/sim_settings_upright.ppm");            // the pair of chrome controls
  must_show("flip chip", "180\xC2\xB0");
  tap_lbl("180\xC2\xB0", 3, 8);
  save("/tmp/sim_settings_flipped.ppm");            // the whole page, turned over
  tap_lbl("180\xC2\xB0", 3, 8);                     // and back, by the same word
  save("/tmp/sim_settings_unflipped.ppm");          // the right way up again

  // NETWORK, the first row on the SIGNER tab, MAINNET -> TESTNET -> SIGNET.
  // MAINNET first in the cycle is deliberate: the very NEXT tap off it turns
  // the row amber, and coming back is two taps with the amber up for both.
  //
  // TESTNET and SIGNET both read tb1..., which is the trap this device cannot
  // catch for you -- so the chip's own name is the only thing that separates
  // them, and the walk photographs each one.
  set_tab(SET_SIGNER);
  // Park on MAINNET first: the amber the frame below is FOR is the row
  // reacting to leaving real bitcoin, and it only appears on the tap that
  // does. The walk arrives here on testnet, so without this the "first flip"
  // frame was one the row had no reason to colour.
  net_to(KISS_NET_MAIN);
  net_to(KISS_NET_TESTNET);                         // the tap off mainnet
  save("/tmp/sim_settings_tn_first.ppm");           // amber row, amber value
  must_show("net testnet", tr(STR_G_TESTNET_NOTE));
  must_show("net testnet names itself", kiss_net_name());
  // SIGNET next, because it is the option that had never existed: the chip,
  // the sub line and the home badge are the only three places on the device
  // that can tell it from TESTNET at all.
  net_to(KISS_NET_SIGNET);
  save("/tmp/sim_settings_signet.ppm");             // the value reads SIGNET
  must_show("net signet names itself", kiss_net_name());
  tap_str(STR_C_BACK, 3, 6);      // BACK, right corner -> home
  save("/tmp/sim_home_signet.ppm");               // badge reads SIGNET, not TESTNET
  must_show("home badge signet", kiss_net_name());
  touch(670, 240); pump(3); release(); pump(6);     // Settings tile
  net_to(KISS_NET_TESTNET);
  save("/tmp/sim_settings_tn.ppm");

  // DENOMINATION has no row any more: the amount on the sign screen IS the
  // switch, and sim_sign_btc above is where the flip is photographed and
  // asserted, in the place an owner actually does it.

  tap_str(STR_C_BACK, 3, 6);      // BACK, right corner -> home
  save("/tmp/sim_home_testnet.ppm");              // home now shows TESTNET badge
  touch(310, 240); pump(3); release(); pump(6);     // Receive: tb1 detail landing
  save("/tmp/sim_recv_tn.ppm");                     // detail, on testnet
  // The list is one tab away. Capture it on testnet so the tb1 lines and the
  // count render at least once outside the fresh-landing default.
  tap_str(STR_R_ALL_ADDR, 3, 40);                   // ALL ADDRESSES tab
  save("/tmp/sim_recv_detail_tn.ppm");              // reused filename: now the list
  // The testnet silent-payment address is one character longer than mainnet
  // (tsp1 vs sp1) and was the only receive QR the walk never rendered, which
  // is where a truncation report landed. Capture both sizes so their decoded
  // payloads can be compared byte-for-byte.
  tap_str(STR_R_TAB_SP, 3, 40);                     // SILENT tab (testnet)
  touch(400, 153); pump(3); release(); pump(6);     // SILENT ADDRESS -> the QR view
  save("/tmp/sim_recv_sp_tn.ppm");                  // folded tsp1, prefix skipped correctly
  touch(196, 248); pump(3); release(); pump(6);     // longest receive payload -> zoom
  save("/tmp/sim_recv_sp_zoom_tn.ppm");
  touch(763, 35); pump(3); release(); pump(6);
  touch(188, 430); pump(3); release(); pump(6);     // SHOW FULL: longest full form
  save("/tmp/sim_recv_sp_full_tn.ppm");
  touch(188, 430); pump(3); release(); pump(6);     // SHOW SHORT before opening help
  // The explainer names the prefixes, so testnet renders a different title
  // ("WHY YOU SEE TB1P") and two more characters of body than mainnet does.
  // Capture the longer one: it is the variant that would overflow first.
  touch(730, 50); pump(3); release(); pump(30);     // ? -> tsp1/tb1p explanation
  save("/tmp/sim_recv_sp_help_tn.ppm");
  tap_str(STR_C_OK, 3, 6);     // OK closes the explanation
  tap_str(STR_C_BACK, 3, 6);     // BACK from SP (leftmost) -> detail
  tap_str(STR_C_BACK, 3, 4);     // BACK from detail (leftmost) -> home
  touch(130, 240); pump(3); release(); pump(6);     // Sign -> chooser
  tap_str(STR_S_FROM_SD, 3, 30);                    // SD CARD tab
  touch(328, 150); pump(3); release(); pump(8);     // file -> verify: TESTNET row
  save("/tmp/sim_verify_tn.ppm");
  tap_str(STR_C_BACK, 3, 6);     // BACK (leftmost) -> the list page
  tap_str(STR_C_BACK, 3, 6);     // BACK -> home
  touch(670, 240); pump(3); release(); pump(6);     // Settings again
  set_tab(SET_SIGNER);
  // By STATE, not by count. The relative "+2 lands on MAINNET" drifted the
  // day SIGNET joined the rotation, and every "mainnet" frame after it had
  // been photographing a test network in silence -- caught only when the
  // KEYS hint stop below became the first CHECK on this leg. This is the
  // shape net_to() was lifted out of; the three flips above now share it.
  net_to(KISS_NET_MAIN);
  tap_str(STR_C_BACK, 3, 4);      // BACK, right corner -> home

  // MAINNET, and this is the whole point of the excursion. 120 stops run after
  // this flip, but not one of them is a screen that BRANCHES on the network:
  // they are the setup, duress and firmware sections. Every screen that reads
  // kiss_testnet() -- home, receive, pairing, wallet info -- was photographed
  // on testnet only, in all 21 locales, for the life of the walk.
  //
  // So the branches that only mainnet takes had never been rendered: the home
  // badge absent rather than present, MAINNET in WT_INK where TESTNET is amber,
  // bc1 and sp1 prefixes where tb1 and tsp1 are one character longer. That last
  // one is a layout difference, not a colour one, and the receive screen folds
  // the address to fit.
  save("/tmp/sim_home_mainnet.ppm");              // home: NO testnet badge
  touch(310, 240); pump(3); release(); pump(6);     // Receive -> bc1 detail
  save("/tmp/sim_recv_mainnet.ppm");                // bc1, no "on testnet" line
  tap_str(STR_R_TAB_SP, 3, 40);                     // SILENT tab
  touch(400, 153); pump(3); release(); pump(6);     // SILENT ADDRESS -> SP view
  save("/tmp/sim_recv_sp_mainnet.ppm");             // sp1, a character shorter
  tap_str(STR_C_BACK, 3, 6);
  tap_str(STR_R_TAB_THIS, 3, 40);                   // back to THIS ADDRESS
  // The refusals, on the same screens that just rendered working: flip the
  // lock, rebuild each, and the QR must be GONE -- not a code encoding the
  // words SESSION LOCKED, which is what these drew before the fix.
  s_sim_session_locked = 1;
  tap_str(STR_R_NEXT_ADDR, 3, 8);   // NEXT rebuilds tab 1 via recv_refresh
  save("/tmp/sim_recv_locked.ppm");                 // the state as words, no QR
  tap_str(STR_R_ALL_ADDR, 3, 40);                   // ALL ADDRESSES tab
  save("/tmp/sim_recv_list_locked.ppm");            // the state on every line
  s_sim_session_locked = 0;
  // ONE back: the list is a tab now, not a screen on top of one, so BACK from
  // it leaves RECEIVE rather than climbing a level that no longer exists.
  tap_str(STR_C_BACK, 3, 6);     // -> home
  {
    // A coordinator's word for the MAINNET chain. The record set on the
    // testnet leg is keyed by chain, so it says nothing here -- and the tile
    // forwards straight to PAIR COORDINATOR while no coordinator has spoken,
    // which is a screen with neither of the two things these stops exist to
    // photograph.
    uint8_t cfp[4];
    kiss_ui_last_fp(cfp);
    kiss_usage_chain_set(cfp, kiss_testnet() ? 1 : 0, kiss_script(), -1, 1);
  }
  // The KEYS tile, the same door sim_winfo uses. Not a Settings row: the
  // network note lives on the section home, and the coordinates differ.
  touch(490, 240); pump(3); release(); pump(6);     // KEYS tile -> section home
  save("/tmp/sim_winfo_mainnet.ppm");               // MAINNET note, INK not WARN;
                                                    // and the POST-OPEN band: the
                                                    // standing statement, because
                                                    // the walk opened [ ? ] long ago
  tap_str(STR_C_BACK, 3, 4);     // -> home
  // The FIRST-RUN state, forced: on mainnet with the hint lane free, an owner
  // who has never opened [ ? ] gets the lowercase line and the breathing mark.
  // The walk consumed its own first open back on the testnet leg, so the seen
  // bit is reset for one frame -- this is the deliverable's other half, and
  // the pair proves the hint STOPS.
  wt_help_seen_set(false);
  touch(490, 240); pump(3); release(); pump(45);    // KEYS tile again, settled
  save("/tmp/sim_winfo_hint.ppm");                  // "new here? that mark..."
  must_show("keys/first-run hint", tr(STR_C_HELP_HINT));
  touch(720, 85); pump(3); release(); pump(30);     // open [ ? ]: hint dies for good
  touch(720, 85); pump(3); release(); pump(30);     // and back to the rows
  tap_str(STR_C_BACK, 3, 4);     // -> home

  // step 7: seed wizard — lock, wipe the seed, KISS again -> first-boot flow
  touch(44, 44); pump(3); release(); pump(20);     // KISS logo -> lock -> menu
  kiss_seed_wipe();                               // pretend a factory-fresh device
  // The whole word, via the same helper every other unlock in this walk uses.
  //
  // This used to be five strokes inline -- K, I and ONE S -- under a comment
  // saying the recogniser reveals as soon as "K I S" satisfies it. It did, and
  // that was the bug: three letters opened the device. The walk had been
  // written around the defect, which is why no gate ever saw it. Drawing the
  // real word here is what makes this stop mean anything.
  draw_cover_word(); release(); pump(20);
  save("/tmp/sim_setup_choose.ppm");                // NEW / RESTORE chooser
  pump(15);                                          // let the K-draw reveal transition settle
                                                     // before the first tap, or it lands dead

  // The seed explainer, through its FIRST door -- the help card on this screen.
  // It had exactly one stop and that stop was on the count screen, which no
  // creation path reaches any more, so removing it left W_WHATSEED_T NEVER
  // OPENED. That is the state this very screen was in for its entire life, and
  // the reason it shipped as a wall of text: no walk stop, so no gate had an
  // opinion. check_screen_coverage.py caught it within a minute here, which is
  // the whole argument for that gate existing.
  //
  // Card at (42, 306) 716x76, so its centre is (400, 344). BACK returns to the
  // chooser because s_whatseed_ret was set by this door.
  touch(400, 344); pump(3); release(); pump(6);     // new here? what a seed phrase is
  save("/tmp/sim_setup_whatseed.ppm");               // YOUR SEED PHRASE
  tap_str(STR_C_BACK, 3, 6);     // BACK -> the chooser

  // A SMARTCARD, the third way in, on a signer with no seed words. The
  // card screen polls the worker every 150 ms, so each state gets 12 frames
  // of 16 ms: 8 can land between two polls and photograph the state before.
  // The
  // simulator has no reader, so the worker is TOLD where it got to
  // (kiss_cardtask_sim_set) and the screen is photographed in every state an
  // owner can see: looking for the reader, for the card, the PIN keyboard,
  // the check and its count, a wrong PIN, and each refusal.
  must_show("card/chooser offers it", tr(STR_W_CARD_BTN));
  tap_str(STR_W_CARD_BTN, 3, 8);
  // Which card first: each row says where the seed lives.
  must_show("card/kind: satochip says it signs", tr(STR_CD_SATO_NOTE));
  must_show("card/kind: seedkeeper says it reads the words", tr(STR_CD_SK_NOTE));
  save("/tmp/sim_card_kind.ppm");
  tap_str(STR_CD_SATO_ROW, 3, 8);
  must_show("card/looking for the reader", tr(STR_CD_READER_B));
  // No card has answered yet, so the title must not name one.
  must_show("card/no reader: plain title", tr(STR_W_CARD_BTN));
  must_not_show("card/no reader: no card named", tr(STR_CD_SATO_T));
  save("/tmp/sim_card_reader.ppm");
  kiss_cardtask_sim_set(CT_FIND_CARD, 0); pump(12);
  must_show("card/reader found", tr(STR_CD_CARD_B));
  must_not_show("card/no card in: no card named", tr(STR_CD_SATO_T));
  save("/tmp/sim_card_insert.ppm");
  kiss_cardtask_sim_set(CT_NEED_PIN, 3); pump(14);  // the PIN keyboard opens itself
  must_show("card/pin keyboard", tr(STR_L_CARD_PIN));
  save("/tmp/sim_card_pin.ppm");
  touch(57, 202); pump(3); release(); pump(3);      // 1, on the number plane
  touch(725, 430); pump(3); release(); pump(6);     // OK: too short, stays up
  must_show("card/pin too short", tr(STR_L_CARD_PIN_LEN));
  save("/tmp/sim_card_pin_short.ppm");
  // The refusal wiped what was typed, so the whole PIN again.
  touch(57, 202); pump(3); release(); pump(3);      // 1
  touch(129, 202); pump(3); release(); pump(3);     // 2
  touch(201, 202); pump(3); release(); pump(3);     // 3
  touch(273, 202); pump(3); release(); pump(3);     // 4
  touch(725, 430); pump(3); release(); pump(8);     // OK -> sent to the card
  if (kiss_ui_active()) {
    printf("FAIL: card/a four digit PIN left the keyboard up\n");
    g_walk_fails++;
  }
  kiss_cardtask_sim_set(CT_UNLOCKING, 5); pump(12);
  save("/tmp/sim_card_checking.ppm");
  kiss_cardtask_sim_set(CT_NEED_PIN, 2); pump(12);   // that PIN was wrong
  must_show("card/wrong pin says tries", tr(STR_CD_ENTER_PIN));
  must_show("card/the card answered: named", tr(STR_CD_SATO_T));
  save("/tmp/sim_card_pin_wrong.ppm");
  // A card this signer has not remembered: the keys are read, but the
  // screen holds until USE THIS CARD; it must not land on its own.
  kiss_cardtask_sim_set(CT_READY, CT_R_NEW); pump(30);
  must_show("card/new card asks first", tr(STR_CD_NEW_B));
  must_show("card/new card waits for use this card", tr(STR_CD_USE_CARD));
  save("/tmp/sim_card_new.ppm");
  kiss_cardtask_sim_fail_save();
  tap_str(STR_CD_USE_CARD, 3, 8); pump(30);
  must_show("card/a failed save says so", tr(STR_CD_E_SAVE_B));
  must_show("card/and offers it again", tr(STR_CD_USE_CARD));
  if (kiss_cardtask_sim_remembered()) {
    printf("FAIL: card/a failed save remembered the card\n");
    g_walk_fails++;
  }
  save("/tmp/sim_card_save_failed.ppm");
  {
    static const struct { int code; const char *name; } F[] = {
      { CT_E_NOT_GENUINE,  "/tmp/sim_card_fake.ppm" },
      { CT_E_STORE_CARD,   "/tmp/sim_card_store.ppm" },
      { CT_E_BLOCKED,      "/tmp/sim_card_blocked.ppm" },
      { CT_E_BLANK,        "/tmp/sim_card_blank.ppm" },
      { CT_E_NOT_SATOCHIP, "/tmp/sim_card_applet.ppm" },
      { CT_E_TWO_FA,       "/tmp/sim_card_2fa.ppm" },
      { CT_E_NOT_CCID,     "/tmp/sim_card_notreader.ppm" },
      { CT_E_GONE,         "/tmp/sim_card_gone.ppm" },
      { CT_E_CARD,         "/tmp/sim_card_noanswer.ppm" },
    };
    for (size_t i = 0; i < sizeof F / sizeof F[0]; i++) {
      kiss_cardtask_sim_set(CT_FAILED, F[i].code); pump(12);
      // Named only when the card itself answered as the kind picked.
      if (F[i].code == CT_E_BLOCKED || F[i].code == CT_E_BLANK ||
          F[i].code == CT_E_TWO_FA)
        must_show(F[i].name, tr(STR_CD_SATO_T));
      else
        must_not_show(F[i].name, tr(STR_CD_SATO_T));
      save(F[i].name);
    }
  }
  kiss_cardtask_sim_set(CT_FAILED, CT_E_NOT_CCID); pump(12);
  must_show("card/not a reader says which USB device", "05e3:0610");
  must_show("card/failure offers another go", tr(STR_C_TRY_AGAIN));
  kiss_cardtask_sim_set(CT_FAILED, CT_E_STORE_CARD); pump(12);
  must_show("card/a store-bought card says why", tr(STR_CD_E_STORE_B));
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> which card
  must_show("card/back to which card", tr(STR_CD_SK_NOTE));
  tap_str(STR_C_BACK, 3, 8);                        // BACK -> the chooser
  must_show("card/back to the chooser", tr(STR_W_SETUP_T));

  // And a card session itself: the home, and the pages that would otherwise
  // describe seed words, a passphrase or silent payments this signer cannot
  // have. Opened through the same landing the card screen uses.
  {
    // Reached the way a new DIY card reaches it: the chooser, the card
    // screen, the keys read, the new card screen, then USE THIS CARD.
    tap_str(STR_W_CARD_BTN, 3, 8);
    tap_str(STR_CD_SATO_ROW, 3, 8);
    kiss_cardtask_sim_set(CT_READY, CT_R_NEW); pump(30);
    if (kiss_session_card()) {
      printf("FAIL: card/a new card opened before USE THIS CARD\n");
      g_walk_fails++;
    }
    tap_str(STR_CD_USE_CARD, 3, 8); pump(60);
    if (!kiss_cardtask_sim_remembered()) {
      printf("FAIL: card/USE THIS CARD did not remember the card\n");
      g_walk_fails++;
    }
    if (!kiss_session_card()) {
      printf("FAIL: card/USE THIS CARD did not open the card session\n");
      g_walk_fails++;
    }
    save("/tmp/sim_card_home.ppm");
    kiss_settings_open(lv_screen_active()); pump(50);
    set_tab(SET_BACKUP);
    must_show("card/backup says the words are on the card", tr(STR_CD_ON_CARD));
    save("/tmp/sim_card_settings_backup.ppm");
    set_tab(SET_SECURITY);
    must_show("card/no ways in to set", tr(STR_CD_NOT_ON_CARD));
    save("/tmp/sim_card_settings_security.ppm");
    tap_str(STR_C_BACK, 3, 20);
    kiss_recv_open_sp(lv_screen_active()); pump(40);
    must_show("card/no silent address", tr(STR_CD_NOT_ON_CARD));
    save("/tmp/sim_card_recv_sp.ppm");
    tap_str(STR_C_BACK, 3, 20);
    touch(44, 44); pump(3); release(); pump(20);    // KISS logo -> lock
    kiss_cardtask_sim_set(CT_IDLE, 0);
    if (kiss_session_card()) {
      printf("FAIL: card/lock left the card session open\n");
      g_walk_fails++;
    }
    draw_cover_word(); release(); pump(20);         // no seed words: the chooser again
    pump(15);
    must_show("card/chooser after the card session", tr(STR_W_SETUP_T));

    // Another card on a signer that remembers one: refused before the PIN,
    // and FORGET OLD CARD is the only way on, behind its own confirmation.
    tap_str(STR_W_CARD_BTN, 3, 8);
    tap_str(STR_CD_SATO_ROW, 3, 8);
    kiss_cardtask_sim_set(CT_FAILED, CT_E_OTHER_CARD); pump(20);
    must_show("card/another card is refused", tr(STR_CD_E_OTHER_B));
    must_show("card/another card offers forget", tr(STR_CD_FORGET));
    save("/tmp/sim_card_other.ppm");
    tap_str(STR_CD_FORGET, 3, 20);
    pump(60);                                       // the card slides in
    must_show("card/forget asks first", tr(STR_CD_FORGET_B));
    if (!kiss_cardtask_sim_remembered()) {
      printf("FAIL: card/the forget screen alone forgot the card\n");
      g_walk_fails++;
    }
    save("/tmp/sim_card_forget.ppm");
    tap_str(STR_CD_FORGET, 3, 20);
    if (kiss_cardtask_sim_remembered()) {
      printf("FAIL: card/FORGET did not forget the card\n");
      g_walk_fails++;
    }
    must_show("card/after forget it looks for a card", tr(STR_CD_READER_B));
    tap_str(STR_C_BACK, 3, 8);
    tap_str(STR_C_BACK, 3, 8);
    must_show("card/back to the chooser after forget", tr(STR_W_SETUP_T));
  }

  // SEEDKEEPER: the card keeps the seed words, the signer reads one set into
  // RAM for this session, asks for the passphrase as an amnesic load does,
  // and the lock takes the words with it.
  {
    static const char *const SK_LABELS[4] = { "main", "savings", "", "old" };
    kiss_cardtask_sim_seeds(SK_LABELS, 4,
        "abandon abandon abandon abandon abandon abandon "
        "abandon abandon abandon abandon abandon about");
    tap_str(STR_W_CARD_BTN, 3, 8);
    tap_str(STR_CD_SK_ROW, 3, 8);
    kiss_cardtask_sim_set(CT_FIND_CARD, 0); pump(20);
    must_show("seedcard/reader found", tr(STR_CD_SK_CARD_B));
    must_not_show("seedcard/no card in: no card named", tr(STR_CD_SK_T));
    save("/tmp/sim_card_sk_insert.ppm");
    kiss_cardtask_sim_set(CT_FAILED, CT_E_NOT_SATOCHIP); pump(12);
    must_show("seedcard/not a seedkeeper", tr(STR_CD_E_SK_APPLET_B));
    kiss_cardtask_sim_set(CT_FAILED, CT_E_BLANK); pump(12);
    must_show("seedcard/not set up", tr(STR_CD_E_SK_BLANK_B));
    kiss_cardtask_sim_set(CT_READY, CT_R_NEW); pump(30);
    must_show("seedcard/new card asks first", tr(STR_CD_USE_CARD));
    tap_str(STR_CD_USE_CARD, 3, 30);
    must_show("seedcard/lists the first label", "main");
    {
      char third[48];
      snprintf(third, sizeof third, tr(STR_CD_SK_NONAME_FMT), 3);
      must_show("seedcard/an unnamed entry by its place", third);
    }
    save("/tmp/sim_card_sk_list.ppm");
    tap_str(STR_H_MORE, 3, 20);
    must_show("seedcard/more shows the rest", "old");
    tap_str(STR_H_MORE, 3, 20);
    (void)tap_row_prefix("savings");
    pump(30);
    if (!kiss_seed_temp_open()) {
      printf("FAIL: seedcard/the words did not open for this session\n");
      g_walk_fails++;
    }
    if (!kiss_ui_active()) {
      printf("FAIL: seedcard/no passphrase prompt after the words\n");
      g_walk_fails++;
    }
    save("/tmp/sim_card_sk_login.ppm");
    type_pass9();
    touch(725, 430); pump(3); release(); pump(25);  // OK -> fingerprint
    tap_str(STR_L_TAP_TO_OPEN, 3, 12);              // TAP TO OPEN -> home
    pump(120);
    if (!kiss_session_live() || kiss_session_card()) {
      printf("FAIL: seedcard/no seed session from the card's words\n");
      g_walk_fails++;
    }
    touch(44, 44); pump(3); release(); pump(20);    // KISS logo -> lock
    if (kiss_seed_temp_open()) {
      printf("FAIL: seedcard/the lock kept the card's words\n");
      g_walk_fails++;
    }
    draw_cover_word(); release(); pump(20);
    pump(15);
    must_show("seedcard/chooser after the session", tr(STR_W_SETUP_T));

    // CANCEL at the passphrase takes the words with it: the next unlock
    // must not find them.
    tap_str(STR_W_CARD_BTN, 3, 8);
    tap_str(STR_CD_SK_ROW, 3, 8);
    kiss_cardtask_sim_set(CT_READY, 0); pump(30);
    (void)tap_row_prefix("main");
    pump(30);
    if (!kiss_seed_temp_open() || !kiss_ui_active()) {
      printf("FAIL: seedcard/second load did not reach the passphrase\n");
      g_walk_fails++;
    }
    touch(200, 430); pump(3); release(); pump(30);  // keyboard CANCEL
    if (kiss_seed_temp_open() || kiss_seed_exists()) {
      printf("FAIL: seedcard/cancel at the passphrase kept the card's words\n");
      g_walk_fails++;
    }
    draw_cover_word(); release(); pump(20);
    pump(15);
    must_show("seedcard/chooser after cancel", tr(STR_W_SETUP_T));

    // Walking away at the passphrase: the idle wipe takes the words and
    // the prompt that was asking for them.
    tap_str(STR_W_CARD_BTN, 3, 8);
    tap_str(STR_CD_SK_ROW, 3, 8);
    kiss_cardtask_sim_set(CT_READY, 0); pump(30);
    (void)tap_row_prefix("main");
    pump(30);
    if (!kiss_seed_temp_open() || !kiss_ui_active()) {
      printf("FAIL: seedcard/third load did not reach the passphrase\n");
      g_walk_fails++;
    }
    kiss_ui_idle_wipe(); pump(30);
    if (kiss_seed_temp_open() || kiss_ui_active()) {
      printf("FAIL: seedcard/the idle wipe kept the card's words\n");
      g_walk_fails++;
    }
    draw_cover_word(); release(); pump(20);
    pump(15);
    must_show("seedcard/chooser after the idle wipe", tr(STR_W_SETUP_T));
    kiss_cardtask_sim_seeds(NULL, 0, NULL);
  }

  // RESTORE, all the way through the warning's exit. This is the first-boot
  // door a real owner reaches, not a direct screen call: every word, both
  // passphrase entries below and every action are real touches.
  touch(218, 240); pump(3); release(); pump(4);     // RESTORE FROM WORDS (row 1)
  // The flag main.c reads to choose the passphrase flow. Restored words get one
  // entry and the fingerprint as the check; invented ones get typed twice. If
  // this ever stops tracking the chooser, a restoring owner is asked to invent
  // a second passphrase and lands in an empty wallet with no error anywhere --
  // so it is asserted on both branches rather than assumed.
  if (!kiss_setup_restoring()) {
    printf("FAIL: setup/restore: chooser took RESTORE, flag says new words\n");
    g_walk_fails++;
  }
  save("/tmp/sim_setup_storage.ppm");               // FLASH / SD CARD / AMNESIC
  touch(174, 144); pump(3); release(); pump(4);     // FLASH
  // restoring asks first what the words are on: paper, a QR or a card. Only
  // typing goes on to the count.
  save("/tmp/sim_setup_restore_how.ppm");           // TYPE / SCAN A QR / SD CARD
  must_show("setup/restore how", tr(STR_W_RESTORE_HOW_S));
  tap_str(STR_W_TYPE_MY_WORDS, 3, 4);               // TYPE MY SEED WORDS
  save("/tmp/sim_setup_count_restore.ppm");         // 12 / 24
  touch(218, 176); pump(3); release(); pump(4);     // 12 WORDS
  save("/tmp/sim_setup_restore.ppm");
  type_restore_prefix(SIM_12_PREFIXES[0]);
  save("/tmp/sim_setup_sug.ppm");                   // suggestions visible
  {
    // The same keys here: the lift types, a slide corrects. "gr" and back.
    unsigned long since = g_pumped;
    char want[96];
    pump(6);
    touch(281, 254); pump(6);                       // 'r' down
    snprintf(want, sizeof want, tr(STR_W_WORD_N_FMT), 1, 12, "g");
    must_show_exact("words/down types nothing", want);
    must_show_exact("words/down shows the letter", "r");
    release(); pump(6);
    snprintf(want, sizeof want, tr(STR_W_WORD_N_FMT), 1, 12, "gr");
    must_show_exact("words/lift types it", want);
    key_slide(202, 254, 281, 254, 12);              // e, corrected to r
    snprintf(want, sizeof want, tr(STR_W_WORD_N_FMT), 1, 12, "grr");
    must_show_exact("words/slide corrects", want);
    // Read the bubble as long as you like: a held letter never repeats, and
    // the slide after a long hold still types the one it ends on.
    touch(202, 254); pump(90);                      // e, held 1.4 s
    must_show_exact("words/a held letter types nothing", want);
    touch(281, 254); pump(60); release(); pump(6);  // on to r, held again
    snprintf(want, sizeof want, tr(STR_W_WORD_N_FMT), 1, 12, "grrr");
    must_show_exact("words/slide after a long hold", want);
    for (int i = 0; i < 3; i++) { touch(752, 374); pump(6); release(); pump(6); }
    snprintf(want, sizeof want, tr(STR_W_WORD_N_FMT), 1, 12, "g");
    must_show_exact("words/back to g", want);
    pump_phase(since);
  }
  touch(55, 182); pump(3); release(); pump(3);     // accept "gravity" -> word 2
  for (size_t i = 1; i < sizeof SIM_12_PREFIXES / sizeof SIM_12_PREFIXES[0]; i++)
    restore_word(SIM_12_PREFIXES[i]);
  pump(30);                                         // words -> passphrase intro
  // The headline, not the title: PASSPHRASE is the English value of more than
  // one key and would pass on whichever screen shows either.
  must_show("setup/restore-ppintro", tr(STR_L_PPINTRO_HEAD));
  if (!act_for(STR_L_PP_TYPE_IT, "setup restore offers")) { /* counted */ }
  // The screen has ONE way forward now, so this is a claim about the whole
  // band rather than about which of two buttons won: nothing here tells
  // someone whose passphrase already exists to invent one.
  must_not_show("setup/restore-no-create-verb", "CREATE PASSPHRASE");
  must_not_show("setup/restore-no-peer-choice", tr(STR_L_NO_PASSPHRASE));
  tap_str(STR_L_PP_TYPE_IT, 3, 8);                  // TYPE IT -> keyboard

  // A restore asks for an EXISTING passphrase. Let one typed byte expire and
  // prove the reset did not turn that instruction into CREATE YOUR PASSPHRASE,
  // which invites the owner to create a different, empty wallet. The saved
  // keyboard is a distinct visual-QA stop for this state.
  touch(46, 278); pump(3); release(); pump(3);      // 'a'
  pump(8200);                                      // 131s > 120s, untouched
  save("/tmp/sim_setup_restore_idle.ppm");
  must_show_exact("setup/restore-idle-caption", tr(STR_L_PASSPHRASE_CAP));
  must_not_show("setup/restore-idle-not-create", tr(STR_L_CREATE_YOUR_PASS));
  must_show("setup/restore-idle-prompt", tr(STR_L_TYPE_PROMPT));
  touch(46, 278); pump(3); release(); pump(3);      // retype the wiped 'a'
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint, once
  must_show("setup/restore-fingerprint", tr(STR_L_TAP_TO_OPEN));
  // Restoring, the seed paper's own code: the seed words alone, never the
  // passphrase's code in the box. The sim's seed words alone are 73C5DA0A.
  save("/tmp/sim_restore_fp_paper.ppm");
  must_show("setup/restore-fp says what the seed paper reads",
            "under them: 73C5DA0A");
  // OTHER CODE: the look alike repairs that keep the checksum, each with its
  // code. Picking word #6 stages those seed words and redraws this screen.
  // The walk's later backup check types the words it restored, so the staged
  // words go back to those after this stop.
  char slip_keep[sizeof s_sim_pending];
  char fp_row_code[40] = "";
  snprintf(slip_keep, sizeof slip_keep, "%s", s_sim_pending);
  // The idle wipe takes the passphrase and the fingerprint screen; the list
  // on top of it must go with them, or a repair would redraw the screen
  // under an empty passphrase. Then type the passphrase again, as above.
  tap_str(STR_L_FP_SLIP_ACT, 3, 8);
  must_show("restore/fp slips: the list opened", tr(STR_W_SLIP_B));
  pump(8200);                                       // 131s > 120s, untouched
  must_not_show("restore/fp slips: idle took the list too", tr(STR_W_SLIP_B));
  g_sim_nslips = 4;                                 // one more than a page
  touch(46, 278); pump(3); release(); pump(3);      // 'a' again
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  must_show("restore/fp slips: back at the fingerprint", tr(STR_L_FP_SLIP_ACT));
  {
    // A tap between the repairs, right over TAP TO OPEN underneath, stops on
    // the list: let through, it committed the typed words mid compare.
    lv_obj_t *open = find_label_obj_exact(lv_screen_active(), tr(STR_L_TAP_TO_OPEN));
    lv_area_t r = {0};
    if (open) lv_obj_get_coords(open, &r);
    tap_str(STR_L_FP_SLIP_ACT, 3, 8);
    if (open) {
      touch_at((r.x1 + r.x2) / 2, (r.y1 + r.y2) / 2); pump(3);
      release(); pump(25);
    }
    if (!open || !s_sim_has_pending || !find_label_text(lv_screen_active(), tr(STR_W_SLIP_B))) {
      printf("FAIL: restore/fp slips: a tap on the list reached TAP TO OPEN\n");
      g_walk_fails++;
    }
  }
  {
    // The fourth repair is a page on, and MORE comes round to the first.
    char fourth[32];
    snprintf(fourth, sizeof fourth, "word #11: %s  ", SIM_WORDS[15 % 24]);
    if (find_label_text(lv_screen_active(), fourth)) {
      printf("FAIL: restore/fp slips: four repairs on one page\n");
      g_walk_fails++;
    }
    tap_str(STR_H_MORE, 3, 8);
    save("/tmp/sim_restore_fp_slips_more.ppm");
    if (!find_label_text(lv_screen_active(), fourth) ||
        !find_label_text(lv_screen_active(), "word #9: feature  ")) {
      printf("FAIL: restore/fp slips: the fourth repair is not behind MORE\n");
      g_walk_fails++;
    }
    tap_str(STR_H_MORE, 3, 8);
  }
  save("/tmp/sim_restore_fp_slips.ppm");
  if (!find_label_text(lv_screen_active(), "word #2: filter  ") ||
      !find_label_text(lv_screen_active(), "word #6: fold  ")) {
    printf("FAIL: restore/fp slips: the two repairs are not offered\n");
    g_walk_fails++;
  }
  {
    lv_obj_t *hit = NULL;
    for (uint32_t i = 0; i < lv_obj_get_child_count(lv_screen_active()) && !hit; i++) {
      lv_obj_t *c = lv_obj_get_child(lv_screen_active(), (int32_t)i);
      if (find_label_text(c, "word #6: fold  ")) hit = c;
    }
    // the repair screen is one child; its row is the clickable inside it
    lv_obj_t *row = NULL;
    for (uint32_t i = 0; hit && i < lv_obj_get_child_count(hit) && !row; i++) {
      lv_obj_t *c = lv_obj_get_child(hit, (int32_t)i);
      if (lv_obj_has_flag(c, LV_OBJ_FLAG_CLICKABLE) && find_label_text(c, "word #6: fold  "))
        row = c;
    }
    // The code the row offers is the code the redrawn screen shows under
    // the seed words: the owner matches it against the paper.
    lv_obj_t *lab = row ? find_label_prefix(row, "word #6: fold  ") : NULL;
    if (lab) snprintf(fp_row_code, sizeof fp_row_code, "under them: %s",
                      lv_label_get_text(lab) + strlen("word #6: fold  "));
    if (row) {
      lv_area_t r; lv_obj_get_coords(row, &r);
      touch_at((r.x1 + r.x2) / 2, (r.y1 + r.y2) / 2); pump(3);
      release(); pump(25);
    }
  }
  if (strlen(fp_row_code) != strlen("under them: ") + 8 ||
      !find_label_text(lv_screen_active(), fp_row_code)) {
    printf("FAIL: restore/fp slips: the row's code is not the one under the words\n");
    g_walk_fails++;
  }
  {
    char want[128];
    snprintf(want, sizeof want, "%s %s %s %s %s fold ", SIM_WORDS[0], SIM_WORDS[1],
             SIM_WORDS[2], SIM_WORDS[3], SIM_WORDS[4]);
    if (strncmp(s_sim_pending, want, strlen(want)) != 0) {
      printf("FAIL: restore/fp slips: word #6 was not staged as fold\n");
      g_walk_fails++;
    }
  }
  {
    // SEARCH BY FINGERPRINT from the repair list. The code of the seed words staged
    // now is already a match: nothing to search for, and BACK twice comes
    // home to the fingerprint screen.
    tap_str(STR_L_FP_SLIP_ACT, 3, 8);
    tap_str(STR_W_FIND_ACT, 3, 8);
    must_show("restore/fp find: asks for the code", tr(STR_W_FIND_S));
    fpfind_type(fp_row_code + strlen("under them: "));
    tap_str(STR_W_FIND_GO, 3, 8);
    save("/tmp/sim_find_same.ppm");
    must_show("restore/fp find: already a match", tr(STR_W_FIND_SAME_B));
    tap_str(STR_C_BACK, 3, 8);
    must_show("restore/fp find: BACK to the code", tr(STR_W_FIND_S));
    // Found, but the staging refuses it: the owner is told, nothing moved.
    {
      char was[sizeof s_sim_pending];
      snprintf(was, sizeof was, "%s", s_sim_pending);
      for (int i = 0; i < 8; i++) tap_str(STR_W_DICE_UNDO, 3, 3);
      fpfind_type("5EED0C0D");
      tap_str(STR_W_FIND_GO, 3, 8);
      pump(300);
      must_show("restore/fp find: found", tr(STR_W_FIND_OK_T));
      g_sim_stage_fail = WSEED_ERR_STAGE_BUSY;
      tap_str(STR_W_FIND_USE, 3, 8);
      g_sim_stage_fail = 0;
      save("/tmp/sim_find_not_taken.ppm");
      must_show("restore/fp find: a refusal says so", tr(STR_W_FIND_NOT_TAKEN_B));
      if (strcmp(was, s_sim_pending) != 0) {
        printf("FAIL: restore/fp find: a refused answer changed the staging\n");
        g_walk_fails++;
      }
      tap_str(STR_C_BACK, 3, 8);
      must_show("restore/fp find: BACK from a refusal", tr(STR_W_FIND_S));
    }
    // A search outlives the login's two minute deadline: on the device it
    // takes minutes with nobody touching. The deadline still takes the
    // passphrase on time; the answer is staged, and the login asks for the
    // passphrase again before any code is shown.
    for (int i = 0; i < 8; i++) tap_str(STR_W_DICE_UNDO, 3, 3);
    char before[sizeof s_sim_pending];
    snprintf(before, sizeof before, "%s", s_sim_pending);
    fpfind_type("5EED0C0D");
    g_sim_find_stride = 8;
    tap_str(STR_W_FIND_GO, 3, 8);
    pump(8200);                                     // 131s; nobody touches
    {
      extern bool kiss_fpfind_test_running(void);
      if (!kiss_fpfind_test_running() ||
          !find_label_text(lv_screen_active(), tr(STR_W_FIND_RUN_T))) {
        printf("FAIL: restore/fp find: the idle deadline ended a search\n");
        g_walk_fails++;
      }
    }
    g_sim_find_stride = 1024;                       // on to the answer
    pump(600);
    must_show("restore/fp find: found after the deadline", tr(STR_W_FIND_OK_T));
    tap_str(STR_W_FIND_USE, 3, 8);
    must_not_show("restore/fp find: closed", tr(STR_W_FIND_OK_T));
    must_not_show("restore/fp find: no code under a wiped passphrase",
                  tr(STR_L_TAP_TO_OPEN));
    must_show("restore/fp find: the passphrase is asked again",
              tr(STR_L_TYPE_PROMPT));
    {
      // word #5 became the found word, the rest as they were
      char want[sizeof s_sim_pending];
      const char *p = before;
      size_t o = 0;
      for (int k = 0; *p && o < sizeof want - 1; k++) {
        size_t l = strcspn(p, " ");
        const char *w = k == 4 ? SIM_WORDS[9] : p;
        size_t wl = k == 4 ? strlen(SIM_WORDS[9]) : l;
        o += (size_t)snprintf(want + o, sizeof want - o, "%s%.*s", k ? " " : "",
                              (int)wl, w);
        p += l;
        while (*p == ' ') p++;
      }
      if (strcmp(s_sim_pending, want) != 0) {
        printf("FAIL: restore/fp find: the answer was not staged after the "
               "deadline\n");
        g_walk_fails++;
      }
    }
    touch(46, 278); pump(3); release(); pump(3);    // 'a' again
    touch(725, 430); pump(3); release(); pump(25);  // OK -> fingerprint
    must_show("restore/fp find: home on the fingerprint", tr(STR_L_TAP_TO_OPEN));
    snprintf(s_sim_pending, sizeof s_sim_pending, "%s", before);
  }
  g_sim_nslips = 2;
  must_show("restore/fp slips: back on the fingerprint", tr(STR_L_TAP_TO_OPEN));
  must_not_show("restore/fp slips: the repair list closed", tr(STR_W_SLIP_B));
  snprintf(s_sim_pending, sizeof s_sim_pending, "%s", slip_keep);
  tap_str(STR_L_TAP_TO_OPEN, 3, 8);                 // commit -> warning
  must_show("setup/restore-warning", tr(STR_L_WARN_T));
  must_show("setup/restore-warning keeps the passphrase",
            tr(STR_L_WARN_WRITE_C));

  // Exercise the other setup caption that must survive the same idle wipe.
  // The exact words and the exact passphrase recreate the restored wallet's
  // fingerprint; this also leaves the warning in its verified state before
  // testing the restore-specific exit below.
  tap_str(STR_L_VERIFY_FULL_BACKUP, 3, 6);          // warning -> rehearsal intro
  // The fingerprint screen is done once its TAP TO OPEN has opened the keys.
  // It used to stay under the warning and under this check with the button
  // live, so a tap through the check opened keys a second time.
  must_not_show("setup/the fingerprint screen is retired",
                tr(STR_L_TAP_TO_OPEN));
  tap_str(STR_W_TYPE_MY_WORDS, 3, 6);               // intro -> recovery keyboard
  // First setup's own check, left in the middle of the words for longer than
  // every deadline a session's check has. It must still be there, with the
  // words typed so far: this one belongs to setup, not to a session, and
  // nothing may lock it away.
  for (size_t i = 0; i < 3; i++) restore_word(SIM_12_PREFIXES[i]);
  pump(19200);                                      // 307s, untouched
  if (!kiss_setup_active()) {
    printf("FAIL: setup/the check of first setup was taken by a deadline\n");
    g_walk_fails++;
  }
  for (size_t i = 3; i < sizeof SIM_12_PREFIXES / sizeof SIM_12_PREFIXES[0]; i++)
    restore_word(SIM_12_PREFIXES[i]);
  pump(4);
  tap_str(STR_C_DONE, 3, 8);                        // words matched -> exact passphrase
  touch(46, 278); pump(3); release(); pump(3);      // 'a'
  pump(8200);                                      // expire it on the verify keyboard
  must_show_exact("setup/verify-idle-caption", tr(STR_L_VERIFY_PASS));
  must_not_show("setup/verify-idle-not-create", tr(STR_L_CREATE_YOUR_PASS));
  must_show("setup/verify-idle-prompt", tr(STR_L_TYPE_PROMPT));
  touch(46, 278); pump(3); release(); pump(3);      // retype the wiped 'a'
  touch(725, 430); pump(3); release(); pump(25);    // exact match -> verified warning
  must_show_exact("setup/restore-backup-verified", tr(STR_L_BACKUP_VERIFIED));
  tap_str(STR_C_I_UNDERSTAND, 3, 30);               // restored: straight to the word
  // Restoring skips the teaching: the owner has a wallet already. But a
  // passphrase was set, so the word is written, or nothing on the cover
  // would reach it.
  if (kiss_duress_ui_active()) {
    printf("FAIL: setup/restore opened the teaching screens\n");
    g_walk_fails++;
  }
  write_word_setup("setup/restore-word");
  must_show("setup/restore-home", tr(STR_H_TILE_SIGN));

  // The rest of this step owns the new-seed screens. Reset like the real erase
  // path, then enter the same chooser on demand so those existing stops keep
  // testing a fresh creation rather than the wallet just restored above.
  kiss_seed_wipe();
  kiss_session_close();
  kiss_duress_forget();
  // A restore whose checksum failed, with two look alike repairs to offer.
  // The stand in staging never refuses, so the seam opens the refusal on the
  // sim's words. A repair is a tap: it stages the mended words and closes.
  {
    extern void kiss_setup_test_check_screen(lv_obj_t *, void (*)(void));
    // Words that pass the checksum and were refused for another reason are
    // not a slip on the paper: no repairs for them.
    kiss_setup_test_check_screen(lv_screen_active(), NULL); pump(8);
    must_not_show("restore/slips: none for valid words", tr(STR_W_SLIP_B));
    g_sim_validate_fail = 1;                        // the words fail the checksum
    g_sim_nslips = 4;                               // one more than a page
    kiss_setup_test_check_screen(lv_screen_active(), NULL); pump(8);
    save("/tmp/sim_restore_slips.ppm");
    must_show("restore/slips: the reason", tr(STR_W_SLIP_B));
    // find_label_text, not must_show: must_show also accepts the first half
    // of a needle, so "word #2: " alone would pass for any word.
    if (!find_label_text(lv_screen_active(), "word #2: filter  ") ||
        !find_label_text(lv_screen_active(), "word #6: fold  ")) {
      printf("FAIL: restore/slips: the two repairs are not offered\n");
      g_walk_fails++;
    }
    // The fourth is a page on, never dropped: it can be the right one.
    {
      char fourth[32];
      snprintf(fourth, sizeof fourth, "word #11: %s  ", SIM_WORDS[15 % 24]);
      if (find_label_text(lv_screen_active(), fourth)) {
        printf("FAIL: restore/slips: four repairs on one page\n");
        g_walk_fails++;
      }
      // Four split two and two: the third waits with the fourth, so no
      // page holds one repair alone on an empty screen.
      if (find_label_text(lv_screen_active(), "word #9: feature  ")) {
        printf("FAIL: restore/slips: four repairs split three and one\n");
        g_walk_fails++;
      }
      tap_str(STR_H_MORE, 3, 8);
      save("/tmp/sim_restore_slips_more.ppm");
      if (!find_label_text(lv_screen_active(), fourth) ||
          !find_label_text(lv_screen_active(), "word #9: feature  ")) {
        printf("FAIL: restore/slips: the third and fourth are not behind MORE\n");
        g_walk_fails++;
      }
      tap_str(STR_H_MORE, 3, 8);                    // and round to the first
      must_show("restore/slips: MORE comes round", "word #2: filter  ");
    }
    tap_str(STR_W_START_OVER, 3, 3);                // only to prove it is there
    if (!kiss_setup_active()) {
      printf("FAIL: restore/slips: START OVER left setup\n");
      g_walk_fails++;
    }
    kiss_setup_test_check_screen(lv_screen_active(), NULL); pump(8);
    tap_str(STR_H_MORE, 3, 8);                      // the page with the fourth
    {                                               // the fourth repair -> staged
      char fourth[32];
      snprintf(fourth, sizeof fourth, "word #11: %s  ", SIM_WORDS[15 % 24]);
      // The row that holds this repair's own label: up from the label, not
      // down from a container, whose first row is another repair.
      lv_obj_t *hit = find_label_prefix(lv_screen_active(), fourth);
      while (hit && !lv_obj_has_flag(hit, LV_OBJ_FLAG_CLICKABLE))
        hit = lv_obj_get_parent(hit);
      if (hit) {
        lv_area_t r; lv_obj_get_coords(hit, &r);
        touch_at((r.x1 + r.x2) / 2, (r.y1 + r.y2) / 2); pump(3);
        release(); pump(6);
      }
    }
    g_sim_nslips = 2;
    g_sim_validate_fail = 0;
    {
      // Exactly the sim's words with word #11 mended: the slot of the page
      // on show, not the same slot of the first page.
      char want[256] = "";
      for (int i = 0; i < 12; i++)
        snprintf(want + strlen(want), sizeof want - strlen(want), "%s%s",
                 i ? " " : "", i == 10 ? SIM_WORDS[15] : SIM_WORDS[i]);
      if (!s_sim_has_pending || strcmp(s_sim_pending, want) != 0) {
        printf("FAIL: restore/slips: the fourth repair was not staged as itself\n");
        g_walk_fails++;
      }
    }
    if (kiss_setup_active()) {
      printf("FAIL: restore/slips: a repair did not carry the restore on\n");
      g_walk_fails++;
      extern void kiss_setup_close_for_test(void);
      kiss_setup_close_for_test(); pump(4);
    }
  }
  // SEARCH BY FINGERPRINT over the check screen: the code under the seed words finds
  // the one wrong seed word, whatever it was written as.
  {
    extern void kiss_setup_test_check_screen(lv_obj_t *, void (*)(void));
    extern void kiss_setup_close_for_test(void);
    kiss_seed_discard();
    g_sim_validate_fail = 1;
    kiss_setup_test_check_screen(lv_screen_active(), NULL); pump(8);
    must_show("find: offered on the check screen", tr(STR_W_FIND_ACT));
    tap_str(STR_W_FIND_ACT, 3, 8);
    save("/tmp/sim_find_entry.ppm");
    must_show("find: asks for the code", tr(STR_W_FIND_S));
    fpfind_type("12345678");
    tap_str(STR_W_DICE_UNDO, 3, 3);
    must_show_exact("find: UNDO takes one back", "1234 567_");
    fpfind_type("9");
    // A code no one mistake gives: every try, then NOT FOUND.
    tap_str(STR_W_FIND_GO, 3, 8);
    save("/tmp/sim_find_run.ppm");
    must_show("find: searching", tr(STR_W_FIND_RUN_S));
    must_show_exact("find: nothing measured yet, nothing done", "0%");
    pump(600);
    save("/tmp/sim_find_none.ppm");
    must_show("find: not found", tr(STR_W_FIND_NONE_B));
    tap_str(STR_C_BACK, 3, 8);
    must_show_exact("find: BACK keeps the code", "1234 5679");
    // A key derivation that failed: not a NOT FOUND, and BACK keeps the code.
    g_sim_find_fail = true;
    tap_str(STR_W_FIND_GO, 3, 24);
    pump(40);
    g_sim_find_fail = false;
    save("/tmp/sim_find_err.ppm");
    must_show("find: a failed search says so", tr(STR_W_FIND_ERR_B));
    must_not_show("find: a failed search is not NOT FOUND", tr(STR_W_FIND_NONE_B));
    tap_str(STR_C_BACK, 3, 8);
    must_show_exact("find: BACK after a failure keeps the code", "1234 5679");
    // The typed seed words could not be judged: no search past them.
    g_sim_find_typed_fail = true;
    tap_str(STR_W_FIND_GO, 3, 24);
    g_sim_find_typed_fail = false;
    must_show("find: typed words not judged says so", tr(STR_W_FIND_ERR_B));
    if (kiss_fpfind_test_running()) {
      printf("FAIL: find: a search started past typed words not judged\n");
      g_walk_fails++;
    }
    tap_str(STR_C_BACK, 3, 8);
    must_show_exact("find: BACK after that keeps the code", "1234 5679");
    for (int i = 0; i < 8; i++) tap_str(STR_W_DICE_UNDO, 3, 3);
    // STOP once a search runs, back to the code. The stopped search must end
    // there: one left running would answer the next SEARCH with its own code.
    fpfind_type("00000000");
    g_sim_find_stride = 8;
    tap_str(STR_W_FIND_GO, 3, 24);
    pump(8200);                       // 131s untouched: setup has no deadline
    g_sim_find_stride = 1024;
    {
      extern bool kiss_fpfind_test_running(void);
      if (!kiss_fpfind_test_running()) {
        printf("FAIL: find: a search in setup ended on its own clock\n");
        g_walk_fails++;
      }
    }
    tap_str(STR_W_FIND_STOP, 3, 8);
    must_show("find: STOP goes back to the code", tr(STR_W_FIND_S));
    {
      extern bool kiss_fpfind_test_running(void);
      if (kiss_fpfind_test_running()) {
        printf("FAIL: find: STOP left the search running\n");
        g_walk_fails++;
      }
    }
    for (int i = 0; i < 8; i++) tap_str(STR_W_DICE_UNDO, 3, 3);
    // Two small mistakes: both fixes said, one rung down, and BACK.
    fpfind_type("5EED0C0E");
    tap_str(STR_W_FIND_GO, 3, 8);
    pump(600);
    save("/tmp/sim_find_found_two.ppm");
    must_show_exact("find: the first of two fixes", "word #3 is club");
    must_show_exact("find: the second of two fixes", "word #7 and word #8 are swapped");
    must_not_show("find: two fixes say no one word typed", "you typed");
    tap_str(STR_C_BACK, 3, 8);
    must_show("find: BACK from two fixes goes to the code", tr(STR_W_FIND_S));
    for (int i = 0; i < 8; i++) tap_str(STR_W_DICE_UNDO, 3, 3);
    fpfind_type("5EED0C0D");
    // The code on the paper: the wrong word found, and taken.
    tap_str(STR_W_FIND_GO, 3, 8);
    pump(600);
    save("/tmp/sim_find_found.ppm");
    must_show_exact("find: the word", "word #5 is fold");
    must_show_exact("find: what was typed", "you typed system");
    tap_str(STR_W_FIND_USE, 3, 8);
    g_sim_validate_fail = 0;
    {
      char want[256] = "";
      for (int i = 0; i < 12; i++)
        snprintf(want + strlen(want), sizeof want - strlen(want), "%s%s",
                 i ? " " : "", i == 4 ? SIM_WORDS[9] : SIM_WORDS[i]);
      if (!s_sim_has_pending || strcmp(s_sim_pending, want) != 0) {
        printf("FAIL: find: the found seed words were not staged\n");
        g_walk_fails++;
      }
    }
    if (kiss_setup_active()) {
      printf("FAIL: find: USE THESE did not carry the restore on\n");
      g_walk_fails++;
      kiss_setup_close_for_test(); pump(4);
    }
    kiss_seed_discard();
  }
  // Valid seed words the staging refuses are not a paper problem: their own
  // screen, never "a word is wrong", and no repairs.
  {
    extern void kiss_setup_test_store_words(lv_obj_t *, void (*)(void));
    extern void kiss_setup_close_for_test(void);
    kiss_seed_discard();
    // Another set of seed words holds the staging: trying again cannot help.
    g_sim_stage_fail = WSEED_ERR_STAGE_BUSY;
    kiss_setup_test_store_words(lv_screen_active(), NULL); pump(8);
    save("/tmp/sim_restore_stage_busy.ppm");
    must_show("restore/stage busy: its own words", tr(STR_W_STAGE_BUSY_B));
    must_not_show("restore/stage busy: no TRY AGAIN", tr(STR_C_TRY_AGAIN));
    tap_str(STR_C_BACK, 3, 6);
    must_show("restore/stage busy: BACK goes to the chooser", tr(STR_W_SETUP_T));
    if (kiss_setup_active()) { kiss_setup_close_for_test(); pump(4); }
    // The flash could not say where to keep them: TRY AGAIN stages the same
    // seed words, with no typing.
    g_sim_stage_fail = WSEED_ERR_STAGE_MODE;
    kiss_setup_test_store_words(lv_screen_active(), NULL); pump(8);
    save("/tmp/sim_restore_stage_fail.ppm");
    must_show("restore/stage fail: its own title", tr(STR_W_STAGE_FAIL_T));
    must_show("restore/stage fail: its own words", tr(STR_W_STAGE_FAIL_B));
    must_not_show("restore/stage fail: not a paper problem", tr(STR_W_CHECK_B));
    if (s_sim_has_pending) {
      printf("FAIL: restore/stage fail: refused words were staged\n");
      g_walk_fails++;
    }
    tap_str(STR_C_TRY_AGAIN, 3, 6);
    {
      char want[256] = "";
      for (int i = 0; i < 12; i++)
        snprintf(want + strlen(want), sizeof want - strlen(want), "%s%s",
                 i ? " " : "", SIM_WORDS[i]);
      if (!s_sim_has_pending || strcmp(s_sim_pending, want) != 0) {
        printf("FAIL: restore/stage fail: TRY AGAIN did not stage the seed words\n");
        g_walk_fails++;
      }
    }
    if (kiss_setup_active()) { kiss_setup_close_for_test(); pump(4); }
    kiss_seed_discard();
  }
  kiss_begin_setup(); pump(20);
  must_show("setup/new-chooser", tr(STR_W_SETUP_T));

  // the real path: CREATE SEED, entropy, quiz, login twice. Creating no longer
  // asks how many words -- it is always 12 -- so FLASH lands on the method
  // choice (camera+taps vs dice). Both branches are visited: the camera one for
  // its layout only (it cannot complete without a sensor), the dice one all the
  // way to a wallet. kisstest covers the real SHA256.
  touch(218, 176); pump(3); release(); pump(4);     // CREATE SEED
  // The other branch of the same flag: these words are being MADE, so the
  // passphrase after them is invented and keeps the type-twice net -- which the
  // walk goes on to exercise a few hundred lines below.
  if (kiss_setup_restoring()) {
    printf("FAIL: setup/new: chooser took CREATE, flag says restoring\n");
    g_walk_fails++;
  }
  touch(174, 144); pump(3); release(); pump(4);     // FLASH -> method choice
  save("/tmp/sim_setup_method.ppm");                // camera+taps vs dice

  // A detour through the CAMERA branch before taking dice. Nothing here can
  // gather entropy without a camera, but every save() in this walk is a stop
  // for sim/overlapcheck.c in all 21 locales, and these two screens had NO
  // coverage at all: the walk went straight to dice, so ADD RANDOMNESS and its
  // explainer were the only setup screens no gate had ever rendered. That is
  // exactly how they drifted off-theme far enough for the owner to find it on
  // hardware. Row 0 of the method screen is 96..192, so 144 is its middle.
  touch(394, 144); pump(3); release(); pump(6);     // camera+taps (row 0)
  save("/tmp/sim_setup_entropy.ppm");               // ADD RANDOMNESS, ready state
  touch(725, 364); pump(3); release(); pump(40);    // "?" on the equation card;
                                                    // 40 = the staggered card
                                                    // intro fully settled
  save("/tmp/sim_setup_ent_why.ppm");               // WHY THREE SOURCES, icon grid
  // No audit detour here: the door was tried for one commit and withdrawn --
  // the owner chose a wizard with nothing extra. The audit's stops live on
  // the Settings path, and the explainer card's text still names the doubt.
  touch(400, 40); pump(3); release(); pump(20);     // tap anywhere -> closes
  pump(20);                                         // entropy screen rebuilds

  // TAP TO ADD RANDOMNESS, and the refusal behind it. Both were NEVER OPENED:
  // the walk stopped at the entropy screen and backed out, so source 3 -- the
  // one screen on this path the owner actually interacts with -- had no gate
  // looking at it in any locale. sim_entropy_cb stands in for the camera.
  tap_str(STR_W_ENT_CAPTURE, 3, 6);     // ADD YOUR TAPS -> the card
  save("/tmp/sim_setup_ent_tap.ppm");               // SOURCE 3, 64 empty segments
  // Part way through, because the empty state proves nothing about the strip:
  // before the first tap the chain is all zeroes and every cell is off, which
  // is indistinguishable from a strip that never updates. Twenty taps in, the
  // segments are partly lit and the bits are live, so a stop here is the only
  // one that can tell those two apart.
  for (int i = 0; i < 20; i++) { touch(400, 260); pump(3); release(); pump(3); }
  pump(6);
  save("/tmp/sim_setup_ent_tap_part.ppm");          // counter climbing, bits live
  // The chip's noise source never came up. This is the ONLY way to reach the
  // refusal -- the other two legs cannot fail after a full 64-tap gate -- and
  // it is why the screen has to be forced rather than walked into. It was a
  // title over a 704px paragraph until something finally rendered it.
  s_sim_trng = false;
  // 100, not 64: the counter caps at WTAP_TARGET and a press that shares a
  // frame with its release never raises CLICKED, so a tight loop lands about
  // a third of its taps. Overshooting is free; undershooting leaves the walk
  // on a half-filled bar photographing it as the refusal.
  for (int i = 0; i < 100; i++) { touch(400, 260); pump(3); release(); pump(3); }
  pump(40);                                         // tap_done_cb holds the full
                                                    // bar 400ms before folding
  save("/tmp/sim_setup_ent_fail.ppm");              // 1 + 2 + 3 -> x, in STOP
  s_sim_trng = true;                                // put the chip back
  tap_str(STR_C_TRY_AGAIN, 3, 6);     // TRY AGAIN -> entropy screen
  tap_str(STR_C_BACK, 3, 4);     // BACK -> choose

  // The same collection with the chip live, which is the path every owner
  // takes and no stop reached: the fold succeeds and the receipt comes up
  // before the words. Its way on has to land on them.
  touch(218, 176); pump(3); release(); pump(4);     // CREATE SEED
  touch(174, 144); pump(3); release(); pump(4);     // FLASH -> method choice
  touch(394, 144); pump(3); release(); pump(6);     // camera+taps (row 0)
  tap_str(STR_W_ENT_CAPTURE, 3, 6);     // ADD YOUR TAPS -> the card
  for (int i = 0; i < 100; i++) { touch(400, 260); pump(3); release(); pump(3); }
  pump(40);                                         // the 400ms full bar, then the fold
  save("/tmp/sim_setup_ent_rcpt.ppm");              // four sources, four tags
  must_show("setup/receipt", tr(STR_W_ENT_RCPT_T));
  tap_str(STR_W_CKSUM_GO, 3, 8);     // SHOW SEED WORDS -> the words
  must_show("setup/receipt-to-words", tr(STR_W_WRITE_T));
  // CANCEL on the words leaves setup, as it does for an owner; the walk comes
  // back in the way it came in the first time.
  tap_str(STR_C_CANCEL, 3, 8);
  kiss_begin_setup(); pump(20);
  must_show("setup/new-chooser-again", tr(STR_W_SETUP_T));

  // The CARDS detour (BLIND DRAW): both lengths, to the picker and back out.
  // The candidate math is stubbed above (first N indices over SIM_WORDS);
  // these stops prove layout in 21 locales, kisstest owns correctness. Method
  // row 2 is 300..396, so 346 is its middle.
  touch(218, 176); pump(3); release(); pump(4);     // CREATE SEED
  touch(174, 144); pump(3); release(); pump(4);     // FLASH -> method choice
  // Straight to the intro at 12: BLIND DRAW no longer asks for a length either,
  // so sim_setup_cards_count is gone with the screen it photographed.
  touch(394, 346); pump(3); release(); pump(4);     // BLIND DRAW (row 2) -> intro, at 12
  save("/tmp/sim_setup_cards_intro.ppm");           // 11 + 1 -> 12, two why blocks
  // The "?" in the equation card's corner: card at x=48,y=128 plus (704-44,12)
  // puts the 30px chip at 708,140, so its centre is 723,155. 40 = the staggered
  // card intro fully settled, same as the dice and entropy explainer stops.
  touch(723, 155); pump(3); release(); pump(40);
  save("/tmp/sim_setup_cards_why.ppm");             // THE 2048 WORD LIST, icon grid
  tap_str(STR_C_OK, 3, 6);     // OK dismisses the explainer
  tap_str(STR_W_TYPE_MY_WORDS, 3, 8);     // TYPE MY WORDS
  save("/tmp/sim_setup_cards_entry.ppm");           // "1/11 _" over the keyboard
  // Eleven DISTINCT, non monotone words. The cards judge links real, so the old
  // "a" eleven times is now the block screen -- see CARDS_BLOCK below, where
  // that shape is typed on purpose. Under the index stub these sit 83 or more
  // apart, far outside WC_NEAR, so an ordinary draw judges clean.
  static const char *CARDS_OK11[11] = {
      "g", "v", "n", "z", "fem", "c", "a", "o", "s", "e", "sy" };
  for (int i = 0; i < 11; i++) restore_word(CARDS_OK11[i]);
  save("/tmp/sim_setup_cards_cksum.ppm");           // THE BUILT IN CHECK, tick chip
  tap_str(STR_W_CKSUM_GO, 3, 8);     // SHOW THE WORDS
  save("/tmp/sim_setup_cards_pick.ppm");            // page 1 of 8: 16 word actions, NEXT
  tap_str(STR_R_NEXT, 3, 8);     // NEXT -> page 2
  save("/tmp/sim_setup_cards_pick2.ppm");           // BACK owns the left slot now
  tap_str(STR_C_BACK, 3, 8);     // BACK -> page 1
  tap_str(STR_C_CANCEL, 3, 8);     // CANCEL -> chooser
  if (s_sim_pending_mode != -1) {
    fprintf(stderr, "cards cancel left storage mode staged\n");
    return 1;
  }
  // The 23 word draw and its single page of 8 candidates are GONE, with the
  // length choice that reached them. Creating makes 12, so the picker is always
  // 128 candidates over 8 pages and sim_setup_cards_pick24 photographs a shape
  // the product no longer builds. kiss_lastword still computes the 8 for a 23
  // word prefix and kisstest still pins it -- restoring a 24 word phrase is
  // untouched. What went is the screen, not the arithmetic.

  // The refused draw. The judge links REAL here, so typing one word eleven
  // times IS the block, rendered rather than described -- the same argument the
  // dice ramp below makes, and the only way any gate ever sees this screen.
  // Two-action row: CANCEL 48..378 (centre 213), START OVER 422..752 (centre 587).
  // pump(8) after each release, not pump(4). Four frames is 64ms and the
  // indev reads a press about every 30ms, so whether the lift is seen before
  // the next press depends on the SAMPLING PHASE -- which is set by how many
  // frames the whole walk has pumped before arriving here. Adding a stop
  // anywhere earlier moved it, this run landed on the wrong side, and the
  // walk photographed the BLIND DRAW intro eleven times over while calling it
  // the refusal screen. 8 is the number docs/house-rules.md measured.
  touch(218, 176); pump(3); release(); pump(8);     // CREATE SEED
  touch(174, 144); pump(3); release(); pump(8);     // FLASH -> method choice
  touch(394, 346); pump(3); release(); pump(8);     // BLIND DRAW
  tap_str(STR_W_TYPE_MY_WORDS, 3, 10);    // TYPE MY WORDS
  must_not_show("cards/left the intro", tr(STR_W_TYPE_MY_WORDS));
  for (int i = 0; i < 11; i++) restore_word("g");   // the same word, eleven times
  save("/tmp/sim_setup_cards_block.ppm");           // NOT A DRAW, flat bars, 2 actions
  tap_str(STR_W_START_OVER, 3, 8);     // START OVER -> empty keyboard
  save("/tmp/sim_setup_cards_retype.ppm");          // "1/11 _": the draw really is gone
  for (int i = 0; i < 11; i++) restore_word("g");   // back to the block
  tap_str(STR_C_CANCEL, 3, 8);     // CANCEL -> chooser
  if (s_sim_pending_mode != -1) {
    fprintf(stderr, "cards block cancel left storage mode staged\n");
    return 1;
  }

  // The other refusal, in the other colour. Ascending index order gives
  // sorted = +1 with no near pairs, so the verdict is SORTED: amber, its own
  // title, and no way past it any more. The chip that used to survive USE
  // ANYWAY onto the checksum card is gone with the pill, so there is no
  // sim_setup_cards_cksum_warn frame -- that screen cannot be reached with a
  // verdict on it.
  // pump(8) EVERYWHERE HERE, and it is the same 8 the block above spells out.
  // This second run was left on 4, which is under the settle the intro needs:
  // the TYPE MY WORDS tap had not landed when the eleven words were typed, so
  // they went into the intro screen, the verdict was never reached, and the
  // walk photographed BLIND DRAW while calling it the refusal. The exact
  // fault the comment above says was fixed once already.
  touch(218, 176); pump(3); release(); pump(8);     // CREATE SEED
  touch(174, 144); pump(3); release(); pump(8);     // FLASH -> method choice
  touch(394, 346); pump(3); release(); pump(8);     // BLIND DRAW
  tap_str(STR_W_TYPE_MY_WORDS, 3, 8);     // TYPE MY WORDS
  must_not_show("cards sorted/left the intro", tr(STR_W_TYPE_MY_WORDS));
  static const char *CARDS_SORTED11[11] = {
      "g", "m", "n", "s", "sy", "fem", "fil", "a", "v", "fol", "c" };
  for (int i = 0; i < 11; i++) restore_word(CARDS_SORTED11[i]);
  save("/tmp/sim_setup_cards_warn.ppm");            // CHECK YOUR WORDS, climbing bars
  must_not_show("cards warn offers no way past", tr(STR_L_USE_ANYWAY));
  tap_str(STR_W_START_OVER, 3, 8);     // START OVER -> empty keyboard
  for (int i = 0; i < 11; i++) restore_word(CARDS_SORTED11[i]);  // back to it
  tap_str(STR_C_CANCEL, 3, 8);     // CANCEL -> chooser
  if (s_sim_pending_mode != -1) {
    fprintf(stderr, "cards warn cancel left storage mode staged\n");
    return 1;
  }

  touch(218, 176); pump(3); release(); pump(4);     // CREATE SEED again
  touch(174, 144); pump(3); release(); pump(4);     // FLASH -> method choice

  // DICE lands on the KEYPAD, not on a count screen. Every creation path makes
  // 12 now, so there is no length to choose and nothing between the method row
  // and the rolling.
  //
  // Two stops died with that screen and are not replaced here, deliberately:
  //
  //   sim_setup_dice_count   -- the screen is gone from this path
  //   sim_setup_whatseed_count -- the seed explainer's SECOND door lived on it.
  //       The door is still built (count_screen's create branch) but nothing
  //       reaches it; check_screen_coverage.py naming it as built-and-never-
  //       captured is the correct report, not a regression to chase.
  //   sim_setup_dice_99      -- the 24 word branch reached DICE_FLOOR_256 and
  //       there is no longer a way to ask for 24 while creating. kisstest still
  //       pins the floor arithmetic; what is gone is the SCREEN that showed it.
  tap_str(STR_W_METHOD_DICE_T, 3, 4);   // DICE row -> the keypad, at 12
  save("/tmp/sim_setup_dice.ppm");                  // empty keypad, six zero columns

  // The coin, which is the same screen in base 2. Visited FIRST and left by
  // BACK, so the dice run below is byte for byte the one that was here before.
  tap_str(STR_W_COIN, 3, 6);          // COIN -> two keys, base 2
  save("/tmp/sim_setup_coin.ppm");                  // 0 / 128, two zero columns
  // 128 flips, checked in and asserted by kisstest: face bits 127382 (floor
  // 110080), step bits 125408 (floor 109220), counts 59/69, no period.
  //
  // A key is tapped by the words ON it. SIM_COIN_OK is the string the device
  // records, HEADS is the key that records a 0, and the walk maps one to the
  // other here -- with no coordinate in between, which is the point: the
  // previous form carried the key centres as literals (x=228 and x=572, row
  // middle y=142) and every one of them was wrong the moment the card moved to
  // the 704 page lane.
  static const char SIM_COIN_OK[] =
      "01010110101000001111111101000011111001110010000010100001100101001"
      "011100011111100111100110001001011110011110111111111100000010101";
  for (int i = 0; i < 128; i++)
    tap_str(SIM_COIN_OK[i] == '0' ? STR_W_COIN_HEADS : STR_W_COIN_TAILS, 4, 4);
  save("/tmp/sim_setup_coin_full.ppm");             // 128, tick chip, DONE live
  tap_str(STR_C_BACK, 3, 6);          // BACK -> the method rows, flips dropped

  // The refusal, in base 2. Its own visit rather than more flips on the run
  // above, because the shot worth keeping there is the healthy one. Alternating
  // is the case a count test cannot see: 64/64 dead level, and every step a
  // change. The verdict screen's two columns are CENTRED in the 704 lane, which
  // is geometry no other stop renders.
  tap_str(STR_W_METHOD_DICE_T, 3, 4);   // DICE row -> the keypad
  tap_str(STR_W_COIN, 3, 6);          // COIN, empty again
  for (int i = 0; i < 128; i++)
    tap_str((i & 1) ? STR_W_COIN_TAILS : STR_W_COIN_HEADS, 4, 4);
  save("/tmp/sim_setup_coin_flag.ppm");             // PATTERN chip, level columns
  tap_str(STR_C_DONE, 3, 6);          // DONE -> refused
  save("/tmp/sim_setup_coin_warn.ppm");             // two centred columns, 2 actions
  tap_str(STR_W_DICE_MORE, 3, 4);     // KEEP GOING -> the keypad, 128 banked
  tap_str(STR_C_BACK, 3, 6);          // BACK -> the method rows
  tap_str(STR_W_METHOD_DICE_T, 3, 4);   // DICE row -> the keypad, back at base 6
  // Roll 50 cycling the six faces. The quality judge links REAL here, and to a
  // real judge this loop is a textbook ramp — so instead of dodging that, it
  // IS the flagged run: perfectly level columns wearing a PATTERN chip, which
  // is the whole argument for judging order and not just counts.
  for (int i = 0; i < 50; i++) {
    const char k[2] = { (char)('1' + i % 6), 0 };
    tap_lbl(k, 4, 4);
  }
  save("/tmp/sim_setup_dice_flag.ppm");             // PATTERN chip over LEVEL bars
  tap_lbl("?", 3, 40);                // the "?" beside the chip; 40 pumps =
                                                    // the card intro settled
  save("/tmp/sim_setup_dice_why.ppm");              // WHAT THIS CHECKS, icon grid
  tap_str(STR_C_OK, 3, 6);     // OK dismisses the explainer
  tap_str(STR_C_DONE, 3, 6);     // DONE -> the verdict screen
  save("/tmp/sim_setup_dice_warn.ppm");             // CHECK YOUR ROLLS, 2 actions, no way past
  // KEEP GOING is the way through a refusal, and it keeps every banked roll --
  // the whole argument for DICE_MAX, which no gate rendered until now.
  tap_str(STR_W_DICE_MORE, 3, 4);     // KEEP GOING -> the keypad
  save("/tmp/sim_setup_dice_kept.ppm");             // still 50, bars unchanged
  tap_str(STR_C_DONE, 3, 6);     // DONE -> refused again
  // START OVER is method_dice_cb, which now asks the count before the keypad,
  // so the length has to be picked again. Without this line the first roll
  // below landed on the count screen instead, quietly leaving 49 rolls in a run
  // the comment underneath says is 50.
  tap_str(STR_W_START_OVER, 3, 4);     // START OVER -> how many words
  touch(218, 144); pump(3); release(); pump(4);     // 12 WORDS -> empty keypad
  // The healthy run: a fixed string that reads as rolled, checked in and
  // asserted OK by kisstest. face bits 128.62 (floor 102.50), step bits 126.61
  // (floor 100.45), counts 10/7/9/9/7/8, no repeating block.
  static const char SIM_DICE_OK[] =
      "14464111145452332224636431261353544615153616323265";
  for (int i = 0; i < 50; i++) {
    const char k[2] = { SIM_DICE_OK[i], 0 };
    tap_lbl(k, 4, 4);
  }
  save("/tmp/sim_setup_dice_full.ppm");             // 50 / 50, tick chip, DONE live
  tap_str(STR_C_DONE, 3, 4);     // DONE -> words
  save("/tmp/sim_setup_words.ppm");                 // 12 words, one page, CANCEL + I WROTE THEM DOWN
  // The checksum card, and the only stop that renders it outside the BLIND
  // DRAW path. Chip is 30px at (722, 24), so its centre is (737, 39); 40 pumps
  // is the staggered card intro settled, same as the dice explainer above.
  touch(737, 39); pump(3); release(); pump(40);
  save("/tmp/sim_setup_words_cksum.ppm");           // THE BUILT IN CHECK, equation + 2 marks
  tap_str(STR_C_OK, 3, 6);     // OK dismisses the explainer
  tap_str(STR_W_WROTE, 3, 4);     // I WROTE THEM DOWN
  save("/tmp/sim_setup_quiz.ppm");
  // SKIP, as an excursion: the gate that says a skipped check is for a test
  // seed only, then CHECK MY WORDS back to the same round of the quiz.
  tap_str(STR_W_QUIZ_SKIP, 3, 8);
  save("/tmp/sim_setup_quiz_skip.ppm");             // SKIP THE CHECK?, test seed yes, real bitcoin no
  must_show("setup/quiz-skip says it is not for real bitcoin",
            tr(STR_W_SKIP_GOES));
  tap_str(STR_W_SKIP_BACK, 3, 6);                   // CHECK MY WORDS -> the quiz again
  // The choices are bare words now, left aligned at 48/428 on the same two
  // row grid, so the taps aim at the words' heads rather than box centres.
  touch(60, 234); pump(3); release(); pump(4);      // round 1: choice 0 correct
  touch(435, 234); pump(3); release(); pump(4);     // round 2: choice 1
  touch(60, 314); pump(3); release(); pump(6);      // round 3: choice 2 -> stored
  save("/tmp/sim_setup_ppintro.ppm");               // PASSPHRASE, one way forward
  // The empty branch, taken as an excursion rather than a commit. It used to
  // be a peer button on the screen above; it is the keyboard's own OK on an
  // empty field now, which is the claim Part 3 makes and the thing that had
  // to still be true before the button could go. It renders the fingerprint
  // screen wearing its no-passphrase notes, and BACK returns to the keyboard
  // the walk was heading for anyway -- one tap has to be enough to change
  // your mind before anything is committed.
  tap_str(STR_L_PP_TYPE_IT, 3, 8);        // TYPE IT -> the keyboard
  touch(725, 430); pump(3); release(); pump(25);    // OK on an EMPTY field
  save("/tmp/sim_setup_fp_nopass.ppm");             // no passphrase: your words alone open it
  must_show("setup/fp-nopass tells the seed paper to take this code",
            tr(STR_L_FP_PAPER_NEW_NOPASS));
  tap_str(STR_C_BACK, 3, 6);     // BACK (48..188) -> the keyboard
  save("/tmp/sim_setup_pass.ppm");                  // CREATE YOUR PASSPHRASE

  // shift semantics. Row 3 is [shift z x c v b n m BKSP] at y=355; shift
  // x=46, z x=135, backspace x=752. The shift key is a chevron in the lower
  // and upper planes and a padlock once caps is locked, so these frames are
  // checked by looking at them, not by reading a label out of the source.
  touch(135, 277); pump(3); release(); pump(3);      // 's': catch the feedback live
  lv_refr_now(NULL);
  save("/tmp/sim_kb_feedback.ppm");                 // key flash + risen callout
  pump(30); touch(752, 355); pump(3); release(); pump(3);
  touch(46, 355); pump(3); release(); pump(4);      // shift once -> one-shot upper
  save("/tmp/sim_kb_shift_on.ppm");                 // upper plane, shift key LIT
  touch(135, 355); pump(3); release(); pump(4);     // Z
  save("/tmp/sim_kb_shift_off.ppm");                // dropped BACK to lowercase
  touch(46, 355); pump(2); release(); pump(2);      // two taps inside 400ms
  touch(46, 355); pump(2); release(); pump(4);
  save("/tmp/sim_kb_caps.ppm");                     // locked: key is the padlock
  touch(135, 355); pump(3); release(); pump(4);     // Z, and the plane MUST stay
  save("/tmp/sim_kb_caps_stays.ppm");
  touch(46, 355); pump(3); release(); pump(4);      // caps off
  // HOLD the shift key = caps lock. This is the gesture people actually reach
  // for; the double tap above is the alternative, not the only way in.
  touch(46, 355); pump(40); release(); pump(4);
  save("/tmp/sim_kb_hold_caps.ppm");                // key must be the padlock
  touch(135, 355); pump(3); release(); pump(4);     // Z, and the plane MUST stay
  save("/tmp/sim_kb_hold_caps_stays.ppm");
  // a SLOW tap on the padlock unlocks; it must NOT also register as a hold and
  // relock
  touch(46, 355); pump(40); release(); pump(4);
  save("/tmp/sim_kb_caps_slow_off.ppm");            // back to the unlit chevron
  touch(135, 355); pump(61); release(); pump(4);    // HOLD z -> Z, still lowercase
  save("/tmp/sim_kb_hold.ppm");

  // Typing keys act on the lift: nothing is typed while the finger is down,
  // sliding corrects the key, a roll on the lift does not, and leaving the
  // keyboard types nothing. SHOW is on so the entry can be read whole.
  {
    unsigned long since = g_pumped;
    touch(696, 38); pump(6); release(); pump(6);
    must_show_exact("keys/before", "ZZZZ");
    // The eye answers over its whole face, its bottom edge and just off it:
    // out of sight and back again, twice.
    {
      lv_obj_t *eye = ctrl_for(LV_SYMBOL_EYE_CLOSE, "eye");
      if (eye) {
        lv_area_t a; lv_obj_get_coords(eye, &a);
        const int cx = (a.x1 + a.x2) / 2;
        const int at[2] = { a.y2 - 1, a.y2 + 3 };
        for (int i = 0; i < 2; i++) {
          touch_at(cx, at[i]); pump(6); release(); pump(6);
          must_not_show("keys/eye edge hides", "ZZZZ");
          touch_at(cx, at[i]); pump(6); release(); pump(6);
          must_show_exact("keys/eye edge shows", "ZZZZ");
        }
      }
    }
    touch(135, 277); pump(6);                       // 's' down
    must_show_exact("keys/down shows the letter", "s");
    must_show_exact("keys/down types nothing", "ZZZZ");
    release(); pump(20);
    must_show_exact("keys/lift types it", "ZZZZs");
    key_slide(135, 277, 222, 277, 12);              // s, corrected to d
    must_show_exact("keys/slide corrects", "ZZZZsd");
    key_slide(135, 277, 222, 277, 3);               // s, the lift rolls onto d
    must_show_exact("keys/a roll keeps the letter", "ZZZZsds");
    key_slide(135, 277, 135, 60, 12);               // s, called off above
    must_show_exact("keys/leaving types nothing", "ZZZZsds");
    key_slide(135, 277, 725, 430, 12);              // s, onto OK: s, never OK
    must_show_exact("keys/a slide never presses OK", "ZZZZsdss");
    key_slide(200, 430, 135, 277, 12);              // CANCEL, slid off
    must_show_exact("keys/CANCEL slid off", "ZZZZsdss");
    must_not_show("keys/CANCEL slid off asks nothing", tr(STR_L_KEEP_GOING));
    touch(135, 277); pump(40); touch(222, 277); pump(40); release(); pump(6);
    must_show_exact("keys/a slide restarts the hold", "ZZZZsdssd");
    for (int i = 0; i < 5; i++) { touch(752, 355); pump(6); release(); pump(6); }
    touch(696, 38); pump(6); release(); pump(6);    // SHOW off again
    pump_phase(since);
  }

  // The two symbol planes: "123" in from the letters, "#+=" across to the
  // second plane, "123" back to the first, "abc" home. Four transitions, and
  // nothing exercised any of them until now, so the plane keys could have been
  // renamed into nothing and every other frame here would still have passed.
  // A passphrase can contain any printable ASCII, and a character the keyboard
  // cannot reach is a wallet that cannot be reopened.
  touch(70, 430); pump(3); release(); pump(4);      // 123 -> symbols
  save("/tmp/sim_kb_sym.ppm");
  touch(46, 277); pump(3); release(); pump(3);      // '!'
  touch(46, 355); pump(3); release(); pump(4);      // #+= -> second plane
  save("/tmp/sim_kb_sym2.ppm");
  touch(580, 277); pump(3); release(); pump(3);     // '{'
  touch(46, 355); pump(3); release(); pump(4);      // 123 -> back to the first
  save("/tmp/sim_kb_sym_back.ppm");
  touch(70, 430); pump(3); release(); pump(4);      // abc -> letters
  save("/tmp/sim_kb_sym_abc.ppm");
  touch(752, 355); pump(3); release(); pump(3);     // drop the two symbols again so
  touch(752, 355); pump(3); release(); pump(3);     // the clear below still empties
  for (int i = 0; i < 8; i++) { touch(752, 355); pump(3); release(); pump(3); }
  save("/tmp/sim_kb_cleared.ppm");                  // back to an empty field
  // CANCEL during setup must confirm (don't throw away a fresh seed on one tap)
  touch(200, 430); pump(3); release(); pump(6);     // CANCEL -> confirm modal
  save("/tmp/sim_setup_cancel.ppm");
  touch(264, 323); pump(3); release(); pump(4);     // KEEP GOING -> back to keyboard
  touch(46, 278); pump(3); release(); pump(3);      // 'a' (deliberately weak)
  touch(725, 430); pump(3); release(); pump(4);     // OK -> weak refusal
  save("/tmp/sim_setup_weak.ppm");                  // modal: one action, BACK
  must_not_show("weak card offers no way past", tr(STR_L_USE_ANYWAY));
  // BACK is the only way off it, and the entry has to survive so the owner
  // lengthens what they typed instead of retyping it.
  touch(400, 372); pump(3); release(); pump(4);     // GO BACK -> keyboard, 'a' intact
  save("/tmp/sim_setup_weak_back.ppm");
  // Eight more, taking it to nine: the shortest passphrase this wizard accepts.
  for (int i = 0; i < 8; i++) { touch(46, 278); pump(6); release(); pump(6); }
  touch(725, 430); pump(3); release(); pump(4);     // OK -> confirm stage
  save("/tmp/sim_setup_pass2.ppm");                 // TYPE IT AGAIN
  // The secret-idle deadline, mid type-twice. TYPE IT AGAIN is holding entry
  // #1 in RAM; two untouched minutes must wipe both entries and put the
  // caption back to the first stage -- and must touch NOTHING else: the
  // staged seed and setup mode survive, and the type-twice below commits the
  // same wallet, which every stop after this one depends on.
  pump(8200);                                       // 131s > 120s, untouched
  must_show("idle-wipe/stage1", tr(STR_L_CREATE_YOUR_PASS));
  must_show("idle-wipe/prompt", tr(STR_L_TYPE_PROMPT));
  type_pass9();                                     // from stage 1 again
  touch(725, 430); pump(3); release(); pump(4);     // OK -> TYPE IT AGAIN
  touch(696, 38); pump(3); release(); pump(3);      // SHOW: make the LVGL copy explicit
  type_pass9();                                     // the same, again
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  // Making the seed with a passphrase: the seed paper gets the seed words
  // alone, the decoy's code, and not the one in the box.
  save("/tmp/sim_setup_fp_paper.ppm");
  must_show("setup/fp tells the seed paper its own code",
            "write 73C5DA0A under them");
  // The fingerprint this wallet is called, read off the glass BEFORE the
  // idle deadline below. The retry must land on the SAME one: the login's
  // 120-second wipe is suppressed while the RECOVER screen holds the staged
  // secret, and if that suppression regressed, TRY AGAIN would commit an
  // empty passphrase and the warning would show a different fingerprint.
  lv_obj_t *fp_lbl = find_hex8(lv_screen_active());
  char fp_hex[16] = "";
  if (!fp_lbl) {
    printf("FAIL: no fingerprint hex on the fp screen\n");
    g_walk_fails++;
  } else {
    snprintf(fp_hex, sizeof fp_hex, "%s", lv_label_get_text(fp_lbl));
  }
  // The commit that could not finish, through the real UI: this TAP TO OPEN
  // commits the staged wallet, and a staged RECOVER result puts the recovery
  // screen where the passphrase warning should be. TRY AGAIN then re-runs
  // the same commit; the teardown under that success path used to
  // dereference the freed entry label (recover_screen had deleted the login
  // and nulled only s_login), which is what this block exists to catch. The
  // retry must also land back on the same warning the flow expects next,
  // because everything below this stop depends on it.
  g_sim_commit_recover = 1;
  tap_str(STR_L_TAP_TO_OPEN, 3, 8);     // TAP TO OPEN -> the RECOVER screen
  must_show("setup/recover", tr(STR_L_RECOVER_T));

  // Past the screen's OWN deadline first. The words have none and must not
  // gain one -- they may be the last copy -- but the passphrase the retry
  // keeps is a secret idling on a device nobody is touching, and five
  // untouched minutes take it. TRY AGAIN then cannot re-derive the wallet
  // whose fingerprint the owner read, so it must ask for the passphrase
  // again: not open the empty-passphrase wallet under that fingerprint, and
  // not sit there doing nothing, which is what refusing silently looked like
  // to the one person holding the only copy.
  pump(19000);                                     // 304s > 300s, untouched
  must_show("recover/expired", tr(STR_L_RECOVER_T));
  tap_str(STR_C_TRY_AGAIN, 3, 30);      // TRY AGAIN with no passphrase left
  save("/tmp/sim_setup_recover_reask.ppm");        // the keyboard, back at stage 1
  must_show("recover/reask", tr(STR_L_TYPE_PROMPT));
  must_show("recover/reask-stage1", tr(STR_L_CREATE_YOUR_PASS));
  if (kiss_ui_recover_active()) {
    printf("FAIL: the reask left the RECOVER screen up over the keyboard\n");
    g_walk_fails++;
  }
  // Type the same passphrase again, through the wizard's own type-twice, and
  // fail the commit once more so the block below still starts where it did.
  type_pass9();                                     // from stage 1
  touch(725, 430); pump(3); release(); pump(4);     // OK -> TYPE IT AGAIN
  type_pass9();                                     // the same, again
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  g_sim_commit_recover = 1;             // the injection is one shot: re-arm it
  tap_str(STR_L_TAP_TO_OPEN, 3, 8);     // TAP TO OPEN -> the RECOVER screen again
  must_show("setup/recover-again", tr(STR_L_RECOVER_T));
  g_sim_commit_recover = 0;
  // The recovery screen, held past the login's 120-second deadline. The
  // staged secret must not inherit the hidden login's idle wipe -- the
  // retry passphrase lives in s_pass, and a wipe would make TRY AGAIN open
  // an empty-passphrase wallet under the stale fingerprint. 131s, matching
  // the type-twice idle stop above.
  pump(8200);
  must_show("recover/idle-survives", tr(STR_L_RECOVER_T));
  save("/tmp/sim_setup_recover_idle.ppm");         // the long-lived RECOVER state itself
  if (!kiss_ui_test_rendered_secret_empty()) {
    printf("FAIL: recovery mask timer repopulated a hidden rendered secret\n");
    g_walk_fails++;
  }
  tap_str(STR_C_TRY_AGAIN, 3, 30);      // TRY AGAIN -> the passphrase warning
  must_show("setup/recover-retry", tr(STR_L_WARN_T));
  // The warning deliberately reuses the fingerprint already shown, so comparing
  // its label alone cannot prove the retry used the retained passphrase. The sim
  // marks an empty-passphrase session as the decoy; this fixture typed "a" and
  // must therefore reopen a non-decoy session after the 131-second wait.
  if (kiss_session_decoy()) {
    printf("FAIL: recovery retry opened the empty-passphrase session\n");
    g_walk_fails++;
  }
  if (fp_hex[0]) {
    lv_obj_t *warn_lbl = find_hex8(lv_screen_active());
    if (!warn_lbl) {
      printf("FAIL: setup/recover-retry: no fingerprint hex on the warning\n");
      g_walk_fails++;
    } else if (strcmp(fp_hex, lv_label_get_text(warn_lbl)) != 0) {
      printf("FAIL: setup/recover-retry: warning names %s, not the %s shown before the idle\n",
             lv_label_get_text(warn_lbl), fp_hex);
      g_walk_fails++;
    }
  }
  save("/tmp/sim_setup_recover_retry.ppm");        // retry landed, teardown held
  lv_refr_now(NULL); pump(2);
  // The same warn screen the retry just landed on, photographed again under
  // the name the docs manifest reads. Identical to the frame above and meant
  // to be: nothing happens between them, and it is the retry landing on this
  // screen that proves the wallet came back. Unchanged is the assertion.
  save("/tmp/sim_setup_warn.ppm");   // unchanged by design; red ring on I UNDERSTAND

  // Optional full recovery rehearsal: all generated words, then the exact
  // passphrase. Prefixes below uniquely put each expected word in suggestion 0.
  tap_str(STR_L_VERIFY_FULL_BACKUP, 3, 6);     // VERIFY MY COPY -> intro
  save("/tmp/sim_setup_rehearse_intro.ppm");
  tap_str(STR_W_TYPE_MY_WORDS, 3, 6);     // TYPE MY WORDS -> keypad
  for (size_t i = 0; i < sizeof SIM_12_PREFIXES / sizeof SIM_12_PREFIXES[0]; i++)
    restore_word(SIM_12_PREFIXES[i]);
  pump(4);                                          // all words -> VERIFIED
  tap_str(STR_C_DONE, 3, 8);     // DONE -> fresh passphrase entry
  save("/tmp/sim_setup_rehearse_pass.ppm");
  type_pass9();                                     // the exact passphrase
  // The rehearsal above completes again now that creating makes 12 words: the
  // prefixes were always written for a 12-word seed, and the wizard's "TEMP
  // probe" switch to 24 had quietly left them one word list out of step. Every
  // frame still CHANGED while it was broken, which is why check_sim_taps.py
  // never flagged it -- it catches dead taps, not taps landing on a wrong but
  // still-live screen.
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  // No TAP TO OPEN tap here. The OK above already lands on the verified warning
  // -- fp_tap_cb goes straight to setup_warn_screen in setup mode -- so the tap
  // that used to sit here was aimed at a screen that had already been left. It
  // survived because (400, 414) fell in the dead gap between VERIFY FULL BACKUP
  // and I UNDERSTAND and did nothing at all. TAP TO OPEN is at the standard
  // right corner now, which is where I UNDERSTAND is, so the same dead tap
  // became a live one and skipped the screen this frame exists to photograph.
  save("/tmp/sim_setup_verified.ppm");              // green full-backup state, at last
  tap_str(STR_C_I_UNDERSTAND, 3, 30);    // I UNDERSTAND -> the two signers

  // The LAST step of setup: the two-signer idea and its rule
  // (kiss_duress_ui.c). KISS opens the decoy; the owner's own word opens the
  // real signer. Taught on a new seed only, and nothing here can be skipped.
  save("/tmp/sim_duress_intro.ppm");                // two ways in
  tap_str(STR_GD_SET_UP_SPARE, 3, 40);    // -> fund the decoy
  save("/tmp/sim_duress_fund.ppm");                 // why the decoy needs coins in it
  tap_str(STR_GD_SET_UP_REAL, 3, 40);    // -> confirm the model
  // Both signers are the same seed words and the passphrase is the only
  // thing between them; an owner who has not understood that funds the
  // wrong one.
  save("/tmp/sim_duress_ack.ppm");
  must_show("duress/ack", tr(STR_L_WARN_T));
  tap_str(STR_C_I_UNDERSTAND, 3, 40);    // -> write your word
  pump(20);
  save("/tmp/sim_word_setup.ppm");                  // YOUR WORD, no CANCEL
  // A first writing that reads as KISS is refused: the cover could never
  // tell it from the decoy's word.
  draw_cover_word();
  pump(8);
  tap_str(STR_GD_WORD_DONE, 3, 8);
  must_show("word/refuses KISS", tr(STR_WI_REF_KISS));
  save("/tmp/sim_word_refuse_kiss.ppm");
  if (gw_stored_any()) {
    printf("FAIL: word/a refused KISS stored something\n");
    g_walk_fails++;
  }
  write_word_setup("setup/new-word");
  save("/tmp/sim_setup_home.ppm");

  // step 8: idle auto-lock — KISS_AUTOLOCK_MS untouched on the home must
  // close the session and land back on the game menu.
  //
  // Keep this ahead of KISS_AUTOLOCK_MS in main.c (300000ms today). When
  // that went from 2min to 5min in efb60bc this pump stayed at 7700 frames
  // (123s), so the lock never fired, the KISS gesture below was drawn onto
  // the still-open home screen, and every frame from here to the end of the
  // walk silently became a copy of whatever tile that opened. The wipe and
  // amnesic-mode steps were dead for four commits and still "passed".
  // tools/check_sim_taps.py is what catches that now; this margin is what
  // stops it happening in the first place.
  // ...and the same clock, run down with the FIRMWARE screen on the glass.
  //
  // This is the real path rather than the contract test at the end of the walk:
  // a live session, Settings opened from the home, Firmware opened from
  // Settings, and nothing touched until the lock fires on its own. The screen
  // used to survive it -- it hangs off the active screen rather than the wallet
  // container kiss_lock() hides, and it was on neither of main.c's lists --
  // so BACK from here rebuilt Settings on a locked device with RECOVERY WORDS
  // one row in, reading a seed the device key still opens.
  //
  // Worth the second 20000 frames. This is the one flow where a gate can stand
  // in for the hardware: nothing here is display, timing or IO, it is only
  // which screens the lock can see.
  //
  // Run on MAINNET, and that is not a detail: a test network gets an hour
  // (KISS_AUTOLOCK_TEST_MS), which at 16ms a pump is 225,000 frames nobody is
  // waiting for. Mainnet is the deadline worth proving anyway -- it is the one
  // guarding coins -- and the two values are asserted against each other here
  // so a future edit cannot quietly hand mainnet the hour instead.
  {
    extern uint32_t sim_autolock_ms(void);
    // Both networks set EXPLICITLY: this used to read "still testnet at this
    // point", which was only true while the drifted cycle above left the walk
    // on a test network through its whole mainnet leg. State the walk assumes
    // is state the walk sets.
    kiss_set_network(KISS_NET_TESTNET);
    uint32_t tn = sim_autolock_ms();
    kiss_set_network(KISS_NET_MAIN);
    uint32_t mn = sim_autolock_ms();
    if (mn != 300000 || tn <= mn) {
      printf("FAIL: auto-lock deadlines: mainnet %u, test network %u\n",
             (unsigned)mn, (unsigned)tn);
      g_walk_fails++;
    }
  }
  touch(670, 240); pump(3); release(); pump(8);     // Settings tile
  set_tab(SET_DEVICE);
  def_row(3, 0);                                    // Firmware
  save("/tmp/sim_fw_before_autolock.ppm");          // up, with the clock running
  if (!kiss_fw_ui_active()) {
    printf("FAIL: firmware screen not open before the auto-lock test\n");
    return 1;
  }
  // The warning first: 30s before the lock a toast floats over whatever is
  // up, and any touch keeps the session. 17200 pumps is ~275s -- inside the
  // warning window, before the 300s lock.
  pump(17200);
  save("/tmp/sim_autolock_warn.ppm");               // the toast over FIRMWARE
  // A touch DISMISSES it and keeps the session: this is the whole promise.
  touch(400, 240); pump(3); release(); pump(8);
  if (!kiss_fw_ui_active()) {
    printf("FAIL: the pre-lock touch should have kept the session\n");
    return 1;
  }
  save("/tmp/sim_autolock_kept.ppm");               // toast gone, screen alive
  pump(20000);                                      // 320s > 300s, untouched
  if (kiss_fw_ui_active()) {
    printf("FAIL: firmware screen survived the idle auto-lock\n");
    return 1;
  }
  if (kiss_settings_active()) {
    printf("FAIL: settings left open under a locked device\n");
    return 1;
  }
  printf("ok: auto-lock closes the firmware screen and settings under it\n");
  save("/tmp/sim_autolock_fw.ppm");                 // the game MENU, nothing over it

  pump(20000);                                      // 320s > 300s + intro settle
  save("/tmp/sim_autolock.ppm");                    // must be the game MENU again
  kiss_set_network(KISS_NET_TESTNET);               // back to what the walk runs on

  // The dead-touch banner, worn by the game cover when the GT911 never came
  // up. Here because this is a locked device showing the menu, which is the
  // state a board with dead touch actually boots into -- and unreachable by
  // walking in the sim by definition, since there is no GT911 here to fail.
  // Taken back down straight away: everything after this photographs its own
  // screen, and a banner left on the active screen would ride all of them.
  {
    extern lv_obj_t *kiss_touch_dead_banner(lv_obj_t *parent);   // main.c
    lv_obj_t *bl = kiss_touch_dead_banner(lv_screen_active());
    pump(20);
    save("/tmp/sim_touch_dead.ppm");                // amber line over the game
    must_show("touch-dead", tr(STR_G_TOUCH_DEAD));
    lv_obj_delete(bl);
    pump(20);
  }

  // Locking forgets the key material. It must also forget WHICH keys: the
  // fingerprint of the last keys unlocked used to outlive kiss_session_close,
  // and the decoy -- which opens with no login screen and sets the chip itself
  // -- would fall back to it if its own derivation ever failed. That is the
  // real keys' fingerprint, on the screen whose entire job is not admitting
  // those keys exist. Counted, not photographed: the leak is a live value, and
  // a frame of the menu looks correct either way.
  {
    uint8_t fp[4];
    kiss_ui_last_fp(fp);
    if (fp[0] || fp[1] || fp[2] || fp[3]) {
      printf("FAIL: lock left the last keys' fingerprint %02X%02X%02X%02X behind\n",
             fp[0], fp[1], fp[2], fp[3]);
      g_walk_fails++;
    }
  }

  // Drop the LVGL indev first, so what follows is a COLD open of the decoy:
  // the state a real device is in at power-on, and the one that shipped broken.
  // The indev is created lazily and the decoy is the only way in that does not
  // pass through the login screen or the wizard, so it arrived without one: the
  // home drew, the game still worked (it reads the touch controller directly),
  // and every LVGL sub-screen below was deaf. Settings looked frozen.
  //
  // This walk missed it because it always ran a full setup first and so was
  // never cold by the time it got here. The taps after this line are the test:
  // check_sim_taps.py fails on an interaction that does not change the screen,
  // which is precisely what a wallet with no indev produces.
  kiss_ui_drop_indev_for_test();

  // THE point of the whole feature: with strokes configured, drawing KISS on
  // its own opens the DECOY straight from the game. No keyboard, no passphrase
  // field, nothing on screen that says a second signer exists. This frame must
  // be a wallet home, not the login.
  for (int i = 0; i <= 9; i++) { touch(140, 120 + i * 20); pump(1); } release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 - i * 13); pump(1); } release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 + i * 15); pump(1); } release(); pump(2);
  for (int i = 0; i <= 8; i++) { touch(285, 130 + i * 21); pump(1); } release(); pump(2);
  touch(420, 140); pump(1); touch(360, 152); pump(1); touch(345, 188); pump(1); touch(400, 212); pump(1);
  touch(422, 250); pump(1); touch(362, 286); pump(1); touch(342, 272); pump(1); release(); pump(2);
  touch(540, 140); pump(1); touch(480, 152); pump(1); touch(465, 188); pump(1); touch(520, 212); pump(1);
  touch(542, 250); pump(1); touch(482, 286); pump(1); touch(462, 272); pump(1); release(); pump(14);
  // The home is on the glass before its keys are. It opens on the modifier
  // window alone now -- the derivation runs beside it on the other core -- so
  // for a few hundred milliseconds this is a signer with no session behind it:
  // fingerprint still scrambling because there is genuinely nothing to resolve
  // to, and every tile refusing touch. Nothing but this stop can see it; the
  // device path is a real PBKDF2 and no gate compiles one.
  save("/tmp/sim_decoy_opening.ppm");               // home up, keys still landing
  pump(140);
  save("/tmp/sim_decoy_home.ppm");                  // decoy home, reached with no login

  // Settings in a DECOY session shows exactly the page every other session
  // shows, WAYS IN ROW INCLUDED: a row that appears for only one of the two
  // signers is the tell. The frame is what proves the two pages match.
  touch(670, 240); pump(3); release(); pump(20);    // SETTINGS tile
  set_tab(SET_SECURITY);
  save("/tmp/sim_decoy_settings.ppm");              // the same SECURITY group
  must_show("decoy/duress row present", tr(STR_WI_ROW));
  tap_str(STR_C_BACK, 3, 20);    // BACK
  touch(44, 44); pump(3); release(); pump(20);     // KISS logo -> lock, back to the game

  // The owner's own word must reach the PASSPHRASE login, not the decoy. The
  // door waits out the pause after the lift (COVER_OPEN_DELAY_MS), so the
  // pump after the draw leaves room for it.
  draw_owner_word();
  pump(45);
  save("/tmp/sim_real_login.ppm");                  // passphrase keyboard, NOT a wallet home
  type_pass9();                                     // the wallet's passphrase
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 140);   // TAP TO OPEN -> home

  // step 9: WIPE WALLET — arm (red), confirm, ERASED screen, OK -> game menu
  touch(670, 240); pump(3); release(); pump(6);     // Settings tile

  // FOUR more screens nothing had ever opened: the duress page itself and all
  // three custom-letter screens behind it. check_screen_coverage.py was the
  // only thing that knew, because a screen with no walk stop is a screen no
  // gate has an opinion on -- and YOUR LETTERS ARE SET was a wall of text for
  // exactly that reason. The duress row is full width at SG_FULL_Y 331.
  // The audit, from its home beside the ways in row. The pill went to a
  // chooser while there were two behind it; the camera audit is gone, so it
  // opens the randomness audit directly. DONE returns here via the done cb.
  //
  // The stub stream is deterministic and rewound here, so the finished frame
  // always shows the score test_rngq.c pinned as golden: 105.920, EVEN.
  sim_rng_rewind();
  set_tab(SET_SECURITY);
  def_row(3, 2);                      // Audit -> the chooser
  save("/tmp/sim_audit_choose.ppm");                // two rows, each stated
  // HOW YOUR KEYS WERE MADE. Nothing is forced here: the record is written by
  // the same funnel the device writes it from, so this photographs whatever the
  // walk last created -- which by this point is the dice run above.
  tap_str(STR_W_MADE_T, 3, 8);        // -> the record
  save("/tmp/sim_made.ppm");                        // MADE BY card + the fold
  must_show("made/method", tr(STR_W_CHOOSE_DICE));
  must_show("made/cap", tr(STR_W_MADE_CAP));
  tap_str(STR_C_BACK, 3, 8);          // BACK -> the chooser
  // The camera path's four chip fold, and the import's absence of one. Forced,
  // because reaching all three states through the wizard would mean creating
  // three wallets and every stop after this one stands on the wallet that is
  // already here. Only the RECORD is forced; the screen reads it as it always
  // does.
  kiss_seed_set_source(WSEED_SRC_MIX);
  tap_str(STR_W_MADE_T, 3, 8);
  save("/tmp/sim_made_mix.ppm");                    // 4 marks + -> YOUR KEYS
  must_show("made/mix", tr(STR_W_CHOOSE_MIX));
  tap_str(STR_C_BACK, 3, 8);
  kiss_seed_set_source(WSEED_SRC_KEF);
  tap_str(STR_W_MADE_T, 3, 8);
  save("/tmp/sim_made_import.ppm");                 // no fold to show, and says so
  must_show("made/import", tr(STR_W_MADE_ELSE));
  tap_str(STR_C_BACK, 3, 8);
  // A coin does not report DICE. Forced for the same reason as the two above:
  // the walk creates one seed, and which source it names is the record talking.
  kiss_seed_set_source(WSEED_SRC_COIN);
  tap_str(STR_W_MADE_T, 3, 8);
  must_show("made/coin", tr(STR_W_COIN));
  tap_str(STR_C_BACK, 3, 8);
  kiss_seed_set_source(WSEED_SRC_DICE);             // back to the truth
  tap_str(STR_W_RNG_T, 3, 8);         // RANDOMNESS AUDIT row -> intro
  save("/tmp/sim_rng_intro.ppm");                   // NOISE row + the why pair
  must_show("rng/provenance", tr(STR_W_RNG_ON));
  tap_str(STR_W_RNG_GO, 3, 8);        // START -> piles fill on an 80ms timer
  pump(40);                            // ~8 ticks in: partial piles, tally live
  save("/tmp/sim_rng_run.ppm");                     // mid fill, fair line crossed
  pump(180);                           // past the 32 ticks the fill needs
  save("/tmp/sim_rng_result.ppm");                  // EVEN + the golden score
  must_show("rng/verdict", tr(STR_W_RNG_EVEN));
  must_show("rng/pass-note", tr(STR_W_RNG_PASS_NOTE));
  must_show("rng/score", "105.920");                // pinned by test_rngq.c
  // The two states an honest chip shows once in 500 runs, rigged: no walk
  // could wait for them and no gate would forgive a flaky needle.
  kiss_rngaudit_sim_result(+1);
  save("/tmp/sim_rng_uneven.ppm");                  // sawtooth, 800.000, retry line
  must_show("rng/uneven", tr(STR_W_DICE_UNEVEN));
  kiss_rngaudit_sim_result(-1);
  save("/tmp/sim_rng_tooeven.ppm");                 // the flat comb, 0.000
  must_show("rng/tooeven", tr(STR_W_RNG_TOOEVEN));
  tap_str(STR_C_DONE, 3, 12);         // DONE -> back to Settings (done cb)

  // The refusal render: the state a device that skipped kiss_trng_start is
  // in. NO SOURCE in the provenance row, the right block carries the refusal
  // and there is no START to tap.
  s_sim_trng = false;
  set_tab(SET_SECURITY);
  def_row(3, 2);                      // Audit -> the chooser
  tap_str(STR_W_RNG_T, 3, 8);         // RANDOMNESS AUDIT row -> intro
  save("/tmp/sim_rng_nosource.ppm");                // refusal: no START action
  must_show("rng/nosource", tr(STR_W_RNG_OFF));
  tap_str(STR_C_BACK, 3, 8);          // BACK -> Settings (done cb)
  s_sim_trng = true;

  set_tab(SET_SECURITY);
  def_row(3, 0);                                    // WAYS IN -> its page
  save("/tmp/sim_settings_duress.ppm");             // YOUR WORD, PASSPHRASE, two actions
  // The page says what the word does and nothing about which signer is which:
  // it is the same page in the decoy, and the decoy never explains itself.
  must_show("waysin/word", tr(STR_WI_WORD_T));
  must_show("waysin/new word", tr(STR_WI_NEW_WORD));
  must_show("waysin/new pass", tr(STR_WI_NEW_PASS));
  tap_str(STR_WI_NEW_WORD, 3, 8);      // WRITE A NEW WORD
  save("/tmp/sim_gword_write.ppm");                 // blank field, no printed word
  draw_own_letters();
  // The ink itself, mid-enrolment and before DONE clears it. The strokes now
  // share one point pool with a per-stroke offset instead of a 12x384
  // rectangle, and a pool wired up wrong draws the right number of lines from
  // the wrong slices -- which every later frame here would still call correct,
  // because they photograph screens the ink is already gone from.
  save("/tmp/sim_gword_ink.ppm");                  // multi-stroke ink, as drawn
  tap_str(STR_GD_WORD_DONE, 3, 8);     // DONE (492..752) -> once more
  save("/tmp/sim_gword_again.ppm");                 // ONCE MORE, field cleared
  draw_own_letters();
  tap_str(STR_GD_WORD_DONE, 3, 8);     // DONE -> the stop screen
  save("/tmp/sim_gword_confirm.ppm");               // KISS WILL STOP WORKING
  slide_fire(STR_WI_HOLD);             // SLIDE TO SAVE
  save("/tmp/sim_gword_done.ppm");                  // YOUR WORD IS SET
  must_show("waysin/done", tr(STR_WI_DONE_T));
  tap_str(STR_C_OK, 3, 8);     // OK (552..752) -> Settings
  set_tab(SET_SECURITY);
  def_row(3, 0);                                    // WAYS IN again
  save("/tmp/sim_settings_duress_set.ppm");         // the same page: nothing reads the word
  must_show("waysin/same page", tr(STR_WI_NEW_WORD));
  // NEW PASSPHRASE: the only route from Settings to the passphrase entry on
  // this page. Opened and left at once; the login screens are walked above.
  tap_str(STR_WI_NEW_PASS, 3, 20);
  save("/tmp/sim_waysin_newpass.ppm");              // the passphrase intro
  must_show("waysin/new pass opens", tr(STR_L_PP_TYPE_IT));
  tap_str(STR_L_PP_TYPE_IT, 3, 10);                 // intro -> the keyboard
  touch(200, 430); pump(3); release(); pump(20);    // CANCEL -> back to Settings
  if (!kiss_settings_active()) {
    printf("FAIL: waysin/new pass: CANCEL did not return to Settings\n");
    g_walk_fails++;
  }
  // The NO UNDO tab: one card, its reason at length, and one button. This tap
  // was a coordinate in the old right column and it has been wrong twice --
  // once at 356, which landed on the full width duress row and walked every
  // frame below through the duress screens while still being called
  // sim_wipe_*, and once at 220, which was only right until the column moved
  // again. It is a named row on a named tab now.
  //
  // The row IS the erase confirm: the chooser that stood between them offered
  // a second door to the same room, and both ended at the same whole partition
  // erase.
  set_tab(SET_NOUNDO);
  // By its label on every board. A fixed y found the action where the English
  // card puts it, and the 7in's CJK card sets it lower: the tap landed on the
  // card, CANCEL was never on screen, and the rest of the zh-CN walk
  // photographed the wrong screens.
  tap_str(STR_I_ERASE_BTN, 3, 8);                   // ERASE SEED WORDS
  lv_refr_now(NULL); pump(2);
  save("/tmp/sim_wipe_confirm.ppm");                // fingerprint, the pair, HOLD
  must_show("erase/title", tr(STR_G_WIPEC_T));
  // 9A2C33E3 is the stub fingerprint of nine 'a's, the shortest passphrase
  // the wizard accepts now. It is a literal because the point of the stop is
  // that the erase screen names WHICH keys before the hold, so it has to be
  // the value the walk actually committed and not whatever is on screen.
  must_show("erase/fingerprint", "9A2C33E3");       // WHICH keys, before the hold
  // a tap is NOT enough: press, release early, nothing must happen
  tap_str(STR_G_HOLD_WIPE, 2, 4);
  save("/tmp/sim_wipe_tap_noop.ppm");               // still the confirm screen
  // The failure first, through the seam, because it is the branch nothing
  // else can reach: the erase REFUSES, the outcome screen says so with the
  // amber lamp and keeps "do not sell or give it away" whole, and BACK
  // returns to the gate for the retry the headline names.
  s_sim_wipe_fail = 1;
  // OUT and BACK. The erase gate takes double travel in place of the 2000ms
  // hold it used to take, so one full stroke arrives at the return leg's word
  // and commits nothing.
  slide_at(208, 430, 340); release(); pump(8);
  must_show("erase/slide back", tr(STR_G_HOLD_WIPE_BACK));
  save("/tmp/sim_wipe_once_more.ppm");              // knob parked, fill spent
  slide_back(348, 430, 340); release(); pump(10);    // the return leg -> refusal
  save("/tmp/sim_wipe_fail.ppm");
  must_show("erase/fail headline", tr(STR_G_NOERASE_NEXT));
  tap_str(STR_C_BACK, 3, 10);                       // -> the gate again
  // The slide sits on the action band (48..378 x WT_ACTION_Y_SLIDE), not on an
  // overlay at 372: the confirmation IS the screen, so it uses the band every
  // other screen puts its actions on. There is no time in this gesture at all
  // any more -- only distance, twice.
  slide_at(208, 430, 165);                          // ~half way: the fill sweeps
  lv_refr_now(NULL);
  save("/tmp/sim_wipe_holding.ppm");                // partial red fill, not fired
  slide_go(340); release(); pump(8);                // leg one arrives
  // Between the legs, because the two of them are the whole safety mechanism
  // and a frame that only shows the end cannot say which one fired.
  save("/tmp/sim_wipe_leg1.ppm");                   // NOW SLIDE BACK + the left mark
  slide_back(348, 430, 340); release(); pump(6);     // leg two -> erased
  save("/tmp/sim_wiped.ppm");                       // SEED WORDS ERASED + two ways off
  must_show("erased", tr(STR_G_ERASED_T));
  // NEW SEED WORDS sits beside OK: erasing in order to make new ones is one
  // tap now, which is the half the deleted chooser used to carry.
  // An action, so find it by label. "NEW SEED WORDS" is the English value of
  // three keys (W_CREATE_NEW, W_NEW_T, W_CHOOSE_NEW) and matches any label
  // carrying those words on any screen.
  if (!act_for(STR_W_CHOOSE_NEW, "erased offers")) { /* counted */ }
  // NEW SEED WORDS, and the wizard must find what a cold boot gives it: no
  // home behind it. With the home still marked on, a lock during the new
  // setup ran over a wizard it does not own, and once the new keys opened
  // it could take the unfinished setup down with them.
  {
    extern bool kiss_home_on_for_test(void);        // main.c
    extern void kiss_setup_close_for_test(void);    // kiss_setup.c
    tap_str(STR_W_CHOOSE_NEW, 3, 30);
    if (!kiss_setup_active()) {
      printf("FAIL: erase/new: NEW SEED WORDS did not open the wizard\n");
      g_walk_fails++;
    }
    if (kiss_home_on_for_test()) {
      printf("FAIL: erase/new: the wizard runs with the home still on\n");
      g_walk_fails++;
    }
    kiss_setup_close_for_test();
    pump(130);
  }
  save("/tmp/sim_wiped_menu.ppm");                  // must be the game MENU

  // ---- the trap: backing out of setup on a signer with no keys ----
  //
  // Here because this is the only place in the walk where the device is
  // genuinely keyless, which is the state a signer ships in and the state
  // nothing had ever asked a question about. Every scripted walk enters the
  // signer by calling draw_cover(), so the walk can never be the one that
  // gets lost.
  //
  // TWO HALVES, and the second is what stops the fix being a decoy leak.
  //
  // Keyless, the first screen of setup must NOT offer CANCEL: there is nothing
  // to cancel to. It used to, and it closed the wizard onto the fruit game,
  // whose only route back into a keyless signer is a gesture printed on a card
  // in the packaging. The two choices on that screen are the way on.
  //
  // With keys, CANCEL must be there and must land on the cover MENU rather
  // than in a ROUND -- the release that deletes the wizard was read by the
  // game's own sampler as a tap on the menu, so leaving setup started playing.
  // The menu is baked artwork with no label in it, so a photograph cannot tell
  // the two apart and no needle can either; this asks the game its own state.
  {
    extern int kiss_game_state_for_test(void);   // main.c
    const int ST_MENU_ = 0;

    kiss_begin_setup(); pump(20);
    must_show("trap/keyless setup opens", tr(STR_W_SETUP_T));
    must_not_show("trap/keyless setup offers no CANCEL", tr(STR_C_CANCEL));
    save("/tmp/sim_setup_keyless.ppm");          // two choices, no way to strand
    extern void kiss_setup_close_for_test(void);   // kiss_setup.c
    kiss_setup_close_for_test();
    pump(10);

    // ...and the same screen on a signer that HAS keys, where the wizard is
    // the Settings door and going back is correct.
    kiss_seed_store("abandon abandon abandon abandon abandon abandon "
                    "abandon abandon abandon abandon abandon about");
    kiss_begin_setup(); pump(20);
    must_show("trap/keyed setup offers CANCEL", tr(STR_C_CANCEL));
    tap_str(STR_C_CANCEL, 3, 30);
    if (kiss_setup_active()) {
      printf("FAIL: trap: CANCEL did not leave the wizard\n");
      g_walk_fails++;
    }
    if (kiss_game_state_for_test() != ST_MENU_) {
      printf("FAIL: trap: CANCEL started the game instead of landing on the cover\n");
      g_walk_fails++;
    }
    save("/tmp/sim_cover_after_cancel.ppm");     // the cover MENU, not a round
    kiss_seed_wipe();
    pump(4);
  }

  // step 10: AMNESIC mode — nothing is stored, so the KISS gesture lands on
  // LOAD YOUR WALLET instead of the wizard, and an encrypted backup is a valid
  // way in.
  // the wipe above already left us locked on the game cover with no seed
  kiss_seed_set_mode(WSEED_MODE_AMNESIC);
  for (int i = 0; i <= 9; i++) { touch(140, 120 + i * 20); pump(1); } release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 - i * 13); pump(1); } release(); pump(2);
  for (int i = 0; i <= 6; i++) { touch(140 + i * 15, 210 + i * 15); pump(1); } release(); pump(2);
  for (int i = 0; i <= 8; i++) { touch(285, 130 + i * 21); pump(1); } release(); pump(2);
  touch(420, 140); pump(1); touch(360, 152); pump(1); touch(345, 188); pump(1); touch(400, 212); pump(1);
  touch(422, 250); pump(1); touch(362, 286); pump(1); touch(342, 272); pump(1); release(); pump(2);
  touch(540, 140); pump(1); touch(480, 152); pump(1); touch(465, 188); pump(1); touch(520, 212); pump(1);
  touch(542, 250); pump(1); touch(482, 286); pump(1); touch(462, 272); pump(1); release(); pump(4);
  save("/tmp/sim_amnesic_load.ppm");                // LOAD YOUR WORDS

  // A QR that is not an encrypted backup. The scan must land on NOT A SEED QR
  // and stage nothing; a plain seed QR lands there too, by decision.
  // BY ITS WORDS. The x here was past the end of the Korean label, so the
  // tap fell on the row rather than its action and every later stop in this
  // flow photographed the chooser.
  tap_str(STR_W_SCAN_KEF_QR, 3, 6);                 // SCAN MY BACKUP
  kiss_scan_inject("not a seed qr at all", 20);
  pump(6);
  save("/tmp/sim_amnesic_qrbad.ppm");               // NOT A SEED QR, nothing loaded
  must_show("non seed QR refused", tr(STR_W_QRBAD_T));
  tap_str(STR_C_TRY_AGAIN, 3, 6);     // TRY AGAIN -> load screen

  // An encrypted PASSPHRASE scanned where a seed backup is expected. It is a
  // well formed envelope this signer can open, and a passphrase of 16 or 32
  // characters is the shape of seed entropy, so with its password it would
  // load as seed words nobody chose. Refused by its name, before a password
  // is asked for.
  tap_str(STR_W_SCAN_KEF_QR, 3, 6);                 // SCAN MY BACKUP
  {
    uint8_t fx[96];
    size_t h = kef_emit_header(fx, sizeof fx,
                               (const uint8_t *)KEF_PASS_TAG "73C5DA0A",
                               KEF_PASS_ID_LEN, KEF_VERSION_AES_GCM,
                               KEF_ITER_STORED);
    for (int i = 0; i < 32; i++) fx[h + i] = (uint8_t)(0xa5 ^ i);  // iv12+ct16+tag4
    kiss_scan_inject((const char *)fx, h + 32);
  }
  pump(6);
  if (kiss_ui_active()) {
    printf("FAIL: restore: a passphrase QR was offered a password prompt\n");
    g_walk_fails++;
    touch(200, 430); pump(3); release(); pump(8);   // CANCEL, so the walk goes on
  } else {
    must_show("restore: a passphrase QR is not a seed backup",
              tr(STR_W_QRBAD_T));
    tap_str(STR_C_TRY_AGAIN, 3, 6);   // TRY AGAIN -> load screen
  }

  // An encrypted backup in a mode this signer refuses: recognized as KEF and
  // refused BEFORE any password is asked for. Version 16 is CTR with the
  // plaintext deflated, and kef_can_open refuses every deflated version:
  // Krux compresses only plaintext a seed backup never is, and this signer
  // carries no inflater. It was version 15, plain CTR, until the opener
  // learned Krux's older modes and 15 became one it opens. The envelope is
  // built with the same kef_emit_header the firmware uses.
  tap_str(STR_W_SCAN_KEF_QR, 3, 6);                 // SCAN MY BACKUP
  {
    uint8_t fx[64];
    size_t h = kef_emit_header(fx, sizeof fx, (const uint8_t *)"id", 2, 16, 10);
    for (int i = 0; i < 24; i++) fx[h + i] = (uint8_t)i;  // iv12+ct8+auth4 shape
    kiss_scan_inject((const char *)fx, h + 24);
  }
  pump(8);
  save("/tmp/sim_kef_badver.ppm");                  // LOCKED BACKUP, no prompt
  must_show("kef refused version", tr(STR_W_KEF_BAD_T));
  tap_str(STR_C_TRY_AGAIN, 3, 6);     // TRY AGAIN -> load screen

  // The locked backup, end to end through the card: picker, one wrong
  // password (the single vague failure), then the right one — and the load
  // continues into the same passphrase screen a scanned seed reaches. This
  // section is the one place the walk can drive the KEF keyboard: no login
  // has ever opened here, so kiss_ui_active() is genuinely false (the step
  // 14 tail cannot say that, which is why it stops at the intro action).
  {
    uint8_t fx[64];
    size_t h = kef_emit_header(fx, sizeof fx, (const uint8_t *)"73C5DA0A", 8,
                               KEF_VERSION_AES_GCM, KEF_ITER_STORED);
    for (int i = 0; i < 32; i++) fx[h + i] = (uint8_t)(0xa5 ^ i);
    FILE *f = sd_fopen("73C5DA0A.kef", "wb");
    if (f) { fwrite(fx, 1, h + 32, f); fclose(f); }
  }
  tap_str(STR_S_FROM_SD, 3, 8);                     // FROM SD CARD -> picker
  save("/tmp/sim_kef_pick.ppm");
  touch(400, 144); pump(3); release(); pump(8);     // the one .kef row
  save("/tmp/sim_kef_open.ppm");                    // BACKUP PASSWORD keyboard
  must_show("kef/open says it is not the passphrase",
            tr(STR_L_KEF_OPEN_PROMPT));
  touch(664, 278); pump(3); release(); pump(3);     // k
  touch(201, 202); pump(3); release(); pump(3);     // e ("ke": wrong on purpose)
  touch(725, 430); pump(3); release(); pump(40);    // OK -> the one vague failure
                                                    // (40: outlive the key pop)
  save("/tmp/sim_kef_open_bad.ppm");
  must_show("kef vague failure", tr(STR_L_KEF_BAD));
  touch(664, 278); pump(3); release(); pump(3);     // k
  touch(201, 202); pump(3); release(); pump(3);     // e
  touch(312, 278); pump(3); release(); pump(3);     // f
  touch(725, 430); pump(3); release(); pump(20);    // OK -> unlocked -> login
  save("/tmp/sim_amnesic_pass.ppm");                // straight to the passphrase

  // A QR the keyboard could not have typed is refused, and the caption says
  // so: it used to drop back to the keyboard with no word at all.
  touch(596, 38); pump(3); release(); pump(6);      // SCAN
  tap_str(STR_L_SCAN_GO, 3, 6);
  kiss_scan_inject("caf\xc3\xa9", 5);              // "cafe" with an accent
  pump(6);
  save("/tmp/sim_pp_scan_refused.ppm");
  must_show("passphrase scan/non-ASCII refused", tr(STR_L_SCAN_REFUSED));

  // An encrypted passphrase QR (Krux's datum tool makes one): the same
  // keyboard asks for that QR's password, a wrong one is the vague failure,
  // CANCEL gives back what was typed before the scan, and the right one
  // fills the field with what was inside. The sim opener answers "kef" with
  // the first 12 sim words, so the count line proves the fill.
  {
    char cnt[64];
    touch(664, 278); pump(3); release(); pump(3);   // k: typed before the scan
    snprintf(cnt, sizeof cnt, tr(STR_L_COUNT_FMT), 1);
    uint8_t fx[64];
    size_t h = kef_emit_header(fx, sizeof fx, (const uint8_t *)"pp", 2,
                               KEF_VERSION_AES_GCM, KEF_ITER_STORED);
    for (int i = 0; i < 32; i++) fx[h + i] = (uint8_t)(0x3c ^ i);
    touch(596, 38); pump(3); release(); pump(6);    // SCAN
    tap_str(STR_L_SCAN_GO, 3, 6);
    kiss_scan_inject((const char *)fx, h + 32); pump(6);
    save("/tmp/sim_pp_kef_ask.ppm");
    must_show("passphrase kef/asks the QR password", tr(STR_L_KEF_OPEN_PROMPT));
    must_not_show("passphrase kef/not refused", tr(STR_L_SCAN_REFUSED));
    touch(664, 278); pump(3); release(); pump(3);   // k
    touch(201, 202); pump(3); release(); pump(3);   // e ("ke": wrong)
    touch(725, 430); pump(3); release(); pump(40);  // OK -> vague failure
    must_show("passphrase kef/wrong password", tr(STR_L_KEF_BAD));
    touch(200, 430); pump(3); release(); pump(6);   // CANCEL -> the passphrase
    must_not_show("passphrase kef/cancel leaves the step",
                  tr(STR_L_KEF_OPEN_PROMPT));
    must_show("passphrase kef/cancel keeps what was typed", cnt);
    touch(596, 38); pump(3); release(); pump(6);    // SCAN again
    tap_str(STR_L_SCAN_GO, 3, 6);
    kiss_scan_inject((const char *)fx, h + 32); pump(6);
    touch(664, 278); pump(3); release(); pump(3);   // k
    touch(201, 202); pump(3); release(); pump(3);   // e
    touch(312, 278); pump(3); release(); pump(3);   // f
    touch(725, 430); pump(3); release(); pump(40);  // OK -> opened
    save("/tmp/sim_pp_kef_open.ppm");
    int n = 0;
    for (int w = 0; w < 12; w++) n += (w ? 1 : 0) + (int)strlen(SIM_WORDS[w]);
    snprintf(cnt, sizeof cnt, tr(STR_L_COUNT_SP_FMT), n, 11);
    must_show("passphrase kef/opened into the field", cnt);
    must_not_show("passphrase kef/step is over", tr(STR_L_KEF_OPEN_PROMPT));
  }

  // a passphrase can come from a QR too, behind one warning screen
  touch(596, 38); pump(3); release(); pump(6);      // SCAN
  save("/tmp/sim_amnesic_ppwarn.ppm");              // PASSPHRASE FROM A QR
  tap_str(STR_L_SCAN_GO, 3, 6);     // SCAN IT (rightmost now) -> camera
  kiss_scan_inject("correct horse battery staple correct horse battery "
                     "staple correct horse battery staple xyz", 90);
  pump(6);
  must_not_show("passphrase scan/used scan clears the refusal",
                tr(STR_L_SCAN_REFUSED));
  touch(696, 38); pump(3); release(); pump(4);      // SHOW
  save("/tmp/sim_kb_show_long.ppm");                // 90 chars, wrapped not "..."
  for (int i = 0; i < 90; i++) { touch(752, 355); pump(1); release(); pump(1); }
  type_pass9();                                     // the wallet's passphrase
  touch(725, 430); pump(3); release(); pump(25);    // OK -> fingerprint
  tap_str(STR_L_TAP_TO_OPEN, 3, 140);   // TAP TO OPEN -> home
  save("/tmp/sim_amnesic_home.ppm");                // an amnesic wallet, unlocked

  // Move the live RAM wallet to SD, lock, then remove the card. KISS must land
  // on INSERT WALLET SD CARD -- never on first-boot setup. A failed retry stays
  // there; reinserting the card carries on to what KISS opens: the decoy.
  kiss_seed_move_to(WSEED_MODE_SD);
  s_sim_sd_present = 0;
  touch(44, 44); pump(3); release(); pump(20);      // explicit lock -> game
  draw_cover();
  save("/tmp/sim_sd_missing.ppm");
  // TRY AGAIN by its label: the fixed point missed the shorter CJK label on
  // the 5in, the gate never left, and the rest of those walks ran under it.
  tap_str(STR_C_TRY_AGAIN, 3, 8);                    // TRY AGAIN, still absent
  save("/tmp/sim_sd_missing_retry.ppm");            // still the missing-card gate
  s_sim_sd_present = 1;
  tap_str(STR_C_TRY_AGAIN, 3, 12);                   // hot-plug retry -> decoy
  pump(120);                                        // let the decoy home land
  save("/tmp/sim_sd_reinserted_decoy.ppm");
  must_not_show("sd/reinserted: KISS never reaches the passphrase",
                tr(STR_L_TYPE_PROMPT));

  // The one time notice after an update from a build with the swipe. It only
  // appears on the first boot of this build, which no walk passes through, so
  // it is opened directly here: a leaf with OK and nothing after it.
  kiss_duress_ui_open_notice(lv_screen_active(), NULL);
  pump(40);
  save("/tmp/sim_waysin_notice.ppm");               // THE WAY IN CHANGED
  must_show("waysin/notice", tr(STR_WI_NOTE_T));
  tap_str(STR_C_OK, 3, 20);
  if (kiss_duress_ui_active()) {
    printf("FAIL: waysin/notice: OK did not close the notice\n");
    g_walk_fails++;
  }

  // The commit that could not finish. A KEEP wallet was replacing another and
  // the replacement may have taken it, so the staged words in RAM are the last
  // copy there is. fp_tap_cb used to answer that with the generic setup STOP,
  // whose body reads "nothing was saved. start again from the menu" -- the one
  // action that destroys what is left.
  //
  // A leaf, opened directly, like the two duress stops above it. Driving it
  // through a real failed commit mid-setup wedged the walk: setup never
  // completes, so every tap after it lands on the wrong screen.
  kiss_ui_test_recover_screen();
  pump(40);
  save("/tmp/sim_ui_recover.ppm");                  // words held, paper first
  must_show("recover", tr(STR_L_RECOVER_T));
  // No longer a leaf that never leaves: the screen has its own registry row
  // now and holds the idle lock off, so left open it would hold it off for
  // the teardown contract checks at the end of the walk too.
  kiss_ui_test_recover_close();
  pump(40);

  // The same screen when an SD to SD replacement wrote its file and the read
  // back failed: the card may hold the new wallet, so it must not read as
  // nothing saved either. A leaf like the one above, for the same reason.
  kiss_ui_test_recover_card_screen();
  pump(40);
  save("/tmp/sim_ui_recover_card.ppm");             // on the card, not checked
  must_show("recover/card", tr(STR_L_RECOVER_CARD_T));
  kiss_ui_test_recover_close();
  pump(40);

  // A commit that saved the wallet and could not forget the replaced way in.
  // Needs a failed flash erase twice over, so the walk opens it directly.
  kiss_ui_test_wayin_left_screen();
  pump(40);
  save("/tmp/sim_ui_wayin_left.ppm");               // old way in not cleared
  must_show("wayin_left", tr(STR_L_WAYIN_LEFT_T));
  kiss_ui_test_wayin_left_close();
  pump(40);

  // The setup stop's two variants that must not say nothing was saved: the
  // save was verified and the session did not open, and a sealed copy the
  // rollback could not remove. Both need storage faults, so opened directly.
  kiss_ui_test_setup_fail_screen(true);
  pump(40);
  save("/tmp/sim_ui_fail_saved.ppm");               // saved, not opened
  must_show("fail/saved", tr(STR_L_FAIL_SAVED_T));
  kiss_ui_test_setup_fail_close();
  pump(40);
  kiss_ui_test_setup_fail_screen(false);
  pump(40);
  save("/tmp/sim_ui_fail_left.ppm");                // a sealed copy left
  must_show("fail/left", tr(STR_L_FAIL_SETUP_T));
  kiss_ui_test_setup_fail_close();
  pump(40);

  // The other half of the same question, and the half that was still lying.
  // YOUR LETTERS ARE SET drew "letters -> SPARE" and "letters + mark -> REAL"
  // on every wallet, including one with no passphrase, where the letters alone
  // The post-setup warning screen in the two STATES no walk ever reached: no
  // passphrase, and a fingerprint that failed to derive. Between them they hid
  // two faults for the life of the screen -- an impossible "TYPE THE EXACT
  // BACKUP PASSPHRASE" on keys that have none, and 00000000 rendered into a
  // value card captioned FINGERPRINT, a code that looks real and was about to
  // be copied onto paper.
  //
  // Neither was a missing screen. check_screen_coverage was green throughout,
  // because the screen HAS a stop -- in the with-passphrase, fingerprint-known
  // combination. A screen is not covered until its branches are.
  {
    (void)kiss_session_open(NULL);                  // no passphrase = the decoy
    kiss_ui_sim_warn_screen(false, true);           // unverified, no fingerprint
    pump(8);
    save("/tmp/sim_warn_nopass_nofp.ppm");          // chip alone, NO value card
    must_not_show("warn/no passphrase has none to write down",
                  tr(STR_L_WARN_WRITE_C));
    kiss_ui_sim_warn_screen(true, false);           // verified, fingerprint back
    pump(8);
    save("/tmp/sim_warn_verified.ppm");             // green chip beside the card
    // The RESTORED branch, which is a THIRD state and not a shade of the
    // unverified one: the rehearsal has not been done, but a backup has just
    // been used, so the chip names the copy that was proved. Forced the same
    // way as the two above -- reaching it by walking would mean erasing and
    // restoring a wallet mid-run.
    {
      const int was_src = kiss_seed_source();
      kiss_seed_set_source(WSEED_SRC_KEF);
      kiss_ui_sim_warn_screen(false, false);
      pump(8);
      save("/tmp/sim_warn_restored.ppm");           // amber chip, not the red one
      must_show("warn/restored names the copy", tr(STR_L_BACKUP_KEF_OPENED));
      must_not_show("warn/restored drops the flat red",
                    tr(STR_L_BACKUP_UNVERIFIED));
      // The OTHER restore wears the longest of the three chips, and it is the
      // one no walk reaches on its own -- so it would have shipped beside a
      // value card in twenty one locales with nothing having measured it.
      kiss_seed_set_source(WSEED_SRC_RESTORE);
      kiss_ui_sim_warn_screen(false, false);
      pump(8);
      save("/tmp/sim_warn_restored_words.ppm");
      must_show("warn/typed restore names the copy",
                tr(STR_L_BACKUP_WORDS_USED));
      kiss_seed_set_source(was_src);
    }
    // The screen owns itself; reopening it deletes the previous one, and the
    // duress excursion below opens a session of its own straight after.
    kiss_ui_sim_warn_screen(false, false);
    pump(8);
  }

  // open the funded wallet and there is no spare to reach. The stroke wizard
  // has refused to describe this signer that way since ST_NOPASS existed; the
  // word wizard never had the guard, so an owner could be told to hand over a
  // word that opens everything.
  //
  // A decoy session is what makes the difference visible: kiss_session_decoy
  // is the same predicate Settings uses to pick between the two stroke
  // wizards. NULL, not "", is what marks a session as the decoy.
  {
    (void)kiss_session_open(NULL);                // no passphrase = the decoy
    kiss_word_ui_open(lv_screen_active(), NULL);
    pump(20);
    draw_own_letters();
    tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> once more
    draw_own_letters();
    tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> the stop screen
    slide_fire(STR_WI_HOLD);           // SLIDE TO SAVE
    save("/tmp/sim_gword_done_nopass.ppm");         // the same done screen as the real signer
    must_show("decoy/word done", tr(STR_WI_DONE_T));
    tap_str(STR_C_OK, 3, 8);   // OK
    kiss_session_close();
  }

  // The write that does not take. Both callers threw gw_stored_set's result
  // away and showed the success screen regardless, so an owner could hold to
  // change their word, read YOUR LETTERS ARE SET, and still be opening the
  // device with KISS -- the one failure they cannot see for themselves, because
  // the device keeps working until the day the new word is needed.
  //
  // Needs the seam: real NVS cannot be told to refuse a write, and a screen the
  // walk cannot reach is a screen no locale was ever measured in.
  {
    (void)gw_stored_set(NULL);         // so a word left behind is this run's
    gw_test_fail_next_set();
    kiss_word_ui_open(lv_screen_active(), NULL);
    pump(20);
    draw_own_letters();
    tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> once more
    draw_own_letters();
    tap_str(STR_GD_WORD_DONE, 3, 8);   // DONE -> the stop screen
    slide_fire(STR_WI_HOLD);           // SLIDE -> the write fails
    save("/tmp/sim_gword_failed.ppm");              // THAT WAS NOT IT, nothing saved
    tap_str(STR_C_OK, 3, 8);   // OK
    if (gw_stored_any()) {
      printf("FAIL: a refused write left a word stored\n");
      return 1;
    }
    printf("ok: a refused write says so and stores nothing\n");
  }



#if KISS_YUBIKEY_PORT
  // The YUBIKEY screens, leaves opened directly like the stops above: the
  // simulator has no USB, so the key's answers come from the watch's seam.
  // Run in the real signer, where setting one up is offered.
  {
    int was_decoy = s_sim_decoy, was_live = s_sim_live;
    s_sim_decoy = 0;
    s_sim_live = 1;
    (void)kiss_duress_key_set(WDK_OFF, NULL);
    kiss_yubikey_ui_open(lv_screen_active(), NULL);
    pump(40);
    save("/tmp/sim_yk_plug.ppm");                   // the same first screen always
    must_show("yk/plug", tr(STR_YK_PLUG_S));
    kiss_ykwatch_sim_set(YW_DONE, 0);               // a key, none set yet
    pump(40);
    save("/tmp/sim_yk_tap.ppm");                    // none set: straight to tap it, twice
    must_show("yk/tap", tr(STR_YK_TAP_T));
    kiss_ykwatch_sim_set(YW_DONE, 1);
    pump(40);
    save("/tmp/sim_yk_set.ppm");
    must_show("yk/set", tr(STR_YK_SET_T));
    kiss_yubikey_ui_lock_close();
    pump(10);

    // Set, as the device's enrol leaves it, then the owner's key answers.
    kiss_duress_key_t rec;
    uint8_t cred[32], hsalt[32], ans[32];
    memset(cred, 0xC1, sizeof cred);
    memset(hsalt, 0x5A, sizeof hsalt);
    memset(ans, 0xA5, sizeof ans);
    char xpub[64];
    (void)kiss_session_xpub(xpub, sizeof xpub);
    if (kiss_duress_key_make(&rec, cred, sizeof cred, hsalt, ans, xpub,
                             kiss_trng_fill) != 0 ||
        kiss_duress_key_set(WDK_ON, &rec) != 0) {
      printf("FAIL: yk: could not store a test record\n");
      g_walk_fails++;
    }
    kiss_yubikey_ui_open(lv_screen_active(), NULL);
    pump(40);
    kiss_ykwatch_sim_set(YW_DONE, 1);
    pump(40);
    save("/tmp/sim_yk_yours.ppm");                  // REPLACE, TURN OFF, DONE
    must_show("yk/yours", tr(STR_YK_TURN_OFF));
    kiss_yubikey_ui_lock_close();
    kiss_ykwatch_forget_proof();
    pump(10);

    kiss_yubikey_ui_open(lv_screen_active(), NULL);
    pump(40);
    kiss_ykwatch_sim_set(YW_DONE, 0);               // someone else's key
    pump(40);
    save("/tmp/sim_yk_not_yours.ppm");
    must_show("yk/not_yours", tr(STR_YK_NOT_YOURS_B));
    kiss_yubikey_ui_lock_close();
    pump(10);

    kiss_yubikey_ui_open(lv_screen_active(), NULL);
    pump(40);
    kiss_ykwatch_sim_set(YW_FAILED, YW_E_PIN);
    pump(40);
    save("/tmp/sim_yk_fail.ppm");
    must_show("yk/fail", tr(STR_YK_E_PIN));
    kiss_yubikey_ui_lock_close();
    kiss_ykwatch_sim_set(YW_IDLE, 0);
    pump(10);

    (void)kiss_duress_key_set(WDK_OFF, NULL);
    s_sim_decoy = was_decoy;
    s_sim_live = was_live;
  }
#endif

  // ---- firmware from the SD card -------------------------------------------
  // Leaves, opened directly, for the reason the duress stops above are: the
  // route in is a row on Settings' DEVICE tab and every screen past the
  // first needs state a desktop build does not have.
  //
  // Without kiss_fw_test_* the sim can only ever reach "cannot be checked":
  // there is no flash and no signing key here, so the value card, the four
  // fact rows, the hold and the writing screen would be shapes no gate had
  // ever measured, in any locale. That is exactly the hole BARE and WALL exist
  // to catch, so the seam is what makes their verdict on these screens mean
  // anything.
  {
    // A real app descriptor: 0xE9 image magic, then ABCD5432 at offset 32 with
    // a version far ahead of any VERSION file, so the scan reads it as newer.
    //
    // 512 + a signature trailer, because a real update .bin is the image
    // followed by KISS_PQSIG_TRAILER_LEN bytes and kiss_fw_scan now says so: a
    // file no bigger than its own trailer has no image under it and comes back
    // as "not firmware". A 512 byte fixture stopped being an image the day the
    // second signature landed, and every screen below it would have gone with
    // it -- silently, since a walk that never reaches a screen still saves a
    // frame of whatever else is up.
    static unsigned char img[512 + 8192];
    memset(img, 0, sizeof img);
    img[0] = 0xE9;
    img[32] = 0x32; img[33] = 0x54; img[34] = 0xCD; img[35] = 0xAB;
    memcpy(img + 32 + 16, "99.0.0", 6);
    // This board's project name, as a real image carries it: the scan skips
    // an image built for the other board before it reads the version.
    snprintf((char *)img + 32 + 48, 32, "%s", kiss_fw_running_project());
    FILE *fw = sd_fopen("kiss-signer-99.0.0.bin", "wb");
    if (fw) { fwrite(img, 1, sizeof img, fw); fclose(fw); }
  }

  // 1. the state a build without the release key reaches: one claim, one line.
  kiss_fw_test_set_available(WFW_ERR_UNSIGNED);
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  save("/tmp/sim_fw_unsigned.ppm");                 // cannot be checked + where it goes

  // 2. the ordinary one: the trade as the headline, two lines, INSTALL.
  kiss_fw_test_set_available(WFW_OK);
  kiss_fw_test_set_install(WFW_OK, 4);
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  save("/tmp/sim_fw_found.ppm");                    // 0.1.0 -> 99.0.0, NEWER
  must_show("fw/newer lamp", tr(STR_G_FW_NEWER_LAMP));

  // The signature line's "?". The whole LINE is the target and the mark is
  // only the sign that says so, so this taps the middle of the row: x is the
  // pane's own centre and y is the second line's top plus half its height,
  // neither of which a translation can move.
  touch(400, 351); pump(3); release(); pump(20);
  save("/tmp/sim_fw_sig_help.ppm");                 // what a signature buys, in prose
  tap_str(STR_C_OK, 3, 8);             // OK closes the card

  tap_str(STR_G_FW_INSTALL, 3, FW_SETTLE);   // INSTALL -> confirm
  save("/tmp/sim_fw_confirm.ppm");                  // the why/risk pair + hold rule

  // The hold, part drawn. The pill is gone and the progress is a fill running
  // along a 330x2 rule, which is the one part of this redesign that only a
  // frame taken DURING the gesture can show -- at rest and at done it is a
  // plain rule either way. 45 frames is 720ms of a 1500ms hold, so the fill is
  // about half across and the label reads KEEP HOLDING.
  {
    lv_obj_t *hp = act_for(STR_G_FW_HOLD, "mid-slide");
    if (hp) {
      lv_area_t a; lv_obj_get_coords(hp, &a);
      slide_at_measured((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2, 165);
      save("/tmp/sim_fw_hold_mid.ppm");             // fill part way, KEEP SLIDING
      // The RESTING label is gone, which is the swap this frame exists to
      // catch. KEEP SLIDING cannot be the needle: Italian and Norwegian
      // render it and the dice screen's KEEP GOING as one word, CONTINUA and
      // FORTSETT, so the assertion cannot say which screen it is on. The two
      // never share a screen, so the copy is fine and only the needle was
      // wrong. SLIDE TO INSTALL is unique in all 21 and is what the label
      // said one frame ago.
      must_not_show("fw/holding", tr(STR_G_FW_HOLD));
      release();
      // THE PAUSE WINDOW. A lift short of the end banks the travel for 800ms
      // instead of throwing it away, and the label stops instructing and
      // starts offering. 6 frames is 96ms in, well inside it.
      pump(6);
      save("/tmp/sim_fw_slide_paused.ppm");         // fill held, KEEP GOING
      // Pinned by two negatives, because KEEP GOING is the passphrase
      // keyboard's word too and a shared needle passes on either screen. The
      // pause is the state where the label is NEITHER the instruction it gave
      // mid-drag nor the word it rests at, and nothing else on the device is.
      must_not_show("fw/slide paused mid-drag", tr(STR_G_FW_KEEP_HOLDING));
      must_not_show("fw/slide paused at rest", tr(STR_G_FW_HOLD));
      // ...and 62 more is 992ms, past the window, so the fill runs back and
      // the label is the screen's own word again before anything looks for it.
      pump(62);
      must_show("fw/slide let go", tr(STR_G_FW_HOLD));
    }
  }

  // Hold well past the 1500ms rather than to the frame it completes on. 95 was
  // 1520ms against a 1500ms hold, and the indev samples the press about every
  // 30ms -- so the press lands one or two frames after the touch, and whether
  // 20ms of margin survives depends on the sampling PHASE, which is set by how
  // many frames the whole walk has pumped before arriving here. Adding stops
  // anywhere earlier moved it, the hold stopped completing, and the two frames
  // below photographed a half filled pill under the names WRITING and
  // FIRMWARE REPLACED. The window this needs to land in is not tight: WRITING
  // stays up FW_LIT_MS (1200ms, 75 frames) before the result replaces it, and
  // the write itself is deferred 30ms behind it.
  slide_fire(STR_G_FW_HOLD);
  // 55 frames into the 1200ms screen, which is where the light band is near
  // the top of its breath. Saved on frame 0 it is at the BOTTOM: bg_opa 64
  // against stop opacities of 26 and 5 quantises a 704px ramp into a single
  // 4-level step, and the frame shows a hard edged rectangle over the left
  // half rather than a wash. Nothing is wrong with the band; the walk was
  // photographing the one moment it cannot be seen.
  //
  // The 55 comes back off the pump below rather than being added to the walk.
  // Total frames through this block is what sets the indev sampling phase for
  // every hold after it, and the comment above is the account of what moving
  // that costs.
  pump(55);
  save("/tmp/sim_fw_writing.ppm");                  // the DARK -> DONE band + the pair
  // 100, not 20. The install is deferred FW_LIT_MS (1200ms, 75 frames) behind
  // the screen that announces it, so the panel can go dark on purpose rather
  // than mid-paint. It used to be one LVGL tick, and 20 frames cleared that
  // easily; at 75 the walk was still on WRITING when it saved the frame it
  // calls sim_fw_done, and check_sim_taps rightly called the two identical.
  pump(45);   // 55 of the original 100 are spent above, waiting for the band
  must_show("fw/replaced", tr(STR_G_FW_OK_T));   // the screen, not a hopeful name
  save("/tmp/sim_fw_done.ppm");                     // FIRMWARE REPLACED + RESTART

  // 3. the refusal that matters most, on the same route: a signature that did
  // not check out has to read as "nothing was written", not as a vague error.
  kiss_fw_test_set_install(WFW_ERR_REJECTED, 2);
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  tap_str(STR_G_FW_INSTALL, 3, FW_SETTLE);   // INSTALL -> confirm
  // 110 pumps, same as the replaced-firmware hold above: 95 was enough only
  // at one indev phase, and any walk insertion upstream shifts the phase —
  // at the wrong one the hold never completed, nothing installed, and this
  // save quietly photographed the confirm screen instead.
  slide_fire(STR_G_FW_HOLD);           // the slide completes, WRITING announces
  pump(100);                           // deferred refusal lands, as above
  save("/tmp/sim_fw_rejected.ppm");    // NOT INSTALLED, in WT_STOP
  must_show("fw/rejected", tr(STR_G_FW_FAIL_T));

  // 3a. the OTHER refusal, which reads the same and means something different.
  //
  // An image that fails here passed the secp256r1 check -- it really is a KISS
  // release, signed with the release key -- and was still refused, because the
  // post quantum signature over the same bytes was missing or wrong. Every
  // release from before the trailer existed lands on this screen, so it is the
  // one an owner is most likely to meet, and "the signature did not check out"
  // would send them hunting for a corrupt download.
  kiss_fw_test_set_install(WFW_ERR_PQ_REJECTED, 2);
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  tap_str(STR_G_FW_INSTALL, 3, FW_SETTLE);
  slide_fire(STR_G_FW_HOLD);
  pump(100);
  save("/tmp/sim_fw_pq_rejected.ppm");
  must_show("fw/pq_rejected", tr(STR_G_FW_FAIL_T));

  // The card is still holding 99.0.0 here, which is the one state the settings
  // page had no way of showing. attention_count counted three facts about the
  // signer and nothing about the card, so an update that had been signed,
  // carried over and physically inserted lit no dot and raised no chip: the
  // only way to find it was to already know. Reported from the bench.
  //
  // Photographed HERE rather than beside the other settings frames because the
  // tab strip is built when the PAGE opens, so the mark needs a fresh open
  // with the image already on the card -- and because writing the fixture up
  // there would put the dot on every settings frame in the walk instead of
  // this one.
  //
  // Settings opens for a live session and for nothing else, and this tail of
  // the walk runs locked, so the stop opens one for the photograph and closes
  // it again.
  kiss_session_open("aaaaaaaaa");
  kiss_settings_open(lv_screen_active());
  pump(50);
  set_tab(SET_DEVICE);
  save("/tmp/sim_settings_fw_waiting.ppm");   // DEVICE dot + the chip counting it
  tap_str(STR_C_BACK, 3, 20);
  kiss_session_close();

  // 3b. a card holding more images than the scan opens.
  //
  // kiss_fw_scan reads descriptors for the first WFW_SCAN_MAX names and the
  // lister hands them over sorted, so past that the screen's answer is about a
  // SUBSET chosen by filename -- and it used to be silent about it. This frame
  // is the harm end to end: thirty 0.0.1 images sorting ahead of the real
  // 99.0.0 one fill the window, the device never opens the file the owner came
  // here to install, and what it offers instead is a genuine older build the
  // signature check has no reason to object to.
  //
  // 30, not WFW_SCAN_MAX + 1: the window has to be filled ENTIRELY by decoys
  // for the real image to disappear, which is the case worth photographing.
  {
    static unsigned char pad[512 + 8192];   // image + trailer, as above
    memset(pad, 0, sizeof pad);
    pad[0] = 0xE9;
    pad[32] = 0x32; pad[33] = 0x54; pad[34] = 0xCD; pad[35] = 0xAB;
    memcpy(pad + 32 + 16, "0.0.1", 5);
    snprintf((char *)pad + 32 + 48, 32, "%s", kiss_fw_running_project());
    for (int i = 0; i < 30; i++) {
      char p[320];
      snprintf(p, sizeof p, "%s/a-crowd-%02d.bin", SIMSD, i);
      FILE *f = fopen(p, "wb");
      if (f) { fwrite(pad, 1, sizeof pad, f); fclose(f); }
    }
  }
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  save("/tmp/sim_fw_crowded.ppm");
  {
    // Counted, not assumed. Earlier steps of this same walk can leave their
    // own .bin on the card, so a hard 31 here passed only for as long as
    // nothing upstream wrote another file, and the first thing it did was
    // fail on a screen that was completely correct.
    int bins = 0;
    DIR *cd = opendir(SIMSD);
    if (cd) {
      struct dirent *de;
      while ((de = readdir(cd)) != NULL) {
        size_t l = strlen(de->d_name);
        if (de->d_name[0] != '.' && l > 4 &&
            strcasecmp(de->d_name + l - 4, ".bin") == 0)
          bins++;
      }
      closedir(cd);
    }
    char want[96];
    snprintf(want, sizeof want, tr(STR_S_FILES_MORE_FMT), WFW_SCAN_MAX, bins);
    must_show("fw/narrowed scan", want);
    if (bins <= WFW_SCAN_MAX) {
      printf("FAIL: fw/narrowed scan: only %d .bin on the card, the window is "
             "%d, so this stop proves nothing\n", bins, WFW_SCAN_MAX);
      g_walk_fails++;
    }
  }
  for (int i = 0; i < 30; i++) {
    char p[320];
    snprintf(p, sizeof p, "%s/a-crowd-%02d.bin", SIMSD, i);
    unlink(p);
  }

  // 4. the offer going BACKWARDS, and then the four refusals nothing had ever
  // photographed.
  //
  // All five are reached by writing a different fixture rather than by a new
  // seam. kiss_fw_scan decides all of this from what is actually on the card,
  // so a seam would be testing the seam; and the downgrade branch in
  // particular is the one state overlapcheck HAS to see, because it is the
  // only one carrying the caution line at 208 and it collided with the rule
  // under it before that line was pinned.
  //
  // A helper rather than five copies: the descriptor is 0xE9, the ABCD5432
  // magic at 32, a version at 48 and a project at 80, and only the version
  // ever changes.
  sd_unlink("kiss-signer-99.0.0.bin");
  {
    static unsigned char fx[512 + 8192];
    memset(fx, 0, sizeof fx);
    fx[0] = 0xE9;
    fx[32] = 0x32; fx[33] = 0x54; fx[34] = 0xCD; fx[35] = 0xAB;
    snprintf((char *)fx + 32 + 48, 32, "%s", kiss_fw_running_project());

    // 4a. older. The lamp says OLDER in amber, the arrow and the version go
    // amber with it, and the caution line appears.
    memcpy(fx + 32 + 16, "0.0.1", 6);
    FILE *f = sd_fopen("kiss-signer-0.0.1.bin", "wb");
    if (f) { fwrite(fx, 1, sizeof fx, f); fclose(f); }
    kiss_fw_ui_open(lv_screen_active(), NULL);
    pump(FW_SETTLE);
    save("/tmp/sim_fw_older.ppm");                  // OLDER + the one line note
    must_show("fw/older lamp", tr(STR_G_FW_OLDER_LAMP));
    must_show("fw/older note", tr(STR_G_FW_DOWN_SHORT));
    tap_str(STR_G_FW_INSTALL, 3, FW_SETTLE);        // the confirm it warns on
    save("/tmp/sim_fw_confirm_down.ppm");           // both rules amber
    must_show("fw/down claim", tr(STR_G_FW_DOWN_H));
    sd_unlink("kiss-signer-0.0.1.bin");

    // 4b. already running. The one refusal that is not a fault: accent and a
    // tick, where the other four wear WT_WARN and a warning triangle.
    memset(fx + 32 + 16, 0, 32);
    snprintf((char *)fx + 32 + 16, 32, "%s", kiss_fw_running_version());
    f = sd_fopen("kiss-signer-same.bin", "wb");
    if (f) { fwrite(fx, 1, sizeof fx, f); fclose(f); }
    kiss_fw_ui_open(lv_screen_active(), NULL);
    pump(FW_SETTLE);
    save("/tmp/sim_fw_same.ppm");                   // already running, in the accent
    must_show("fw/same", tr(STR_G_FW_SAME_H));
    sd_unlink("kiss-signer-same.bin");

    // 4c. too big for the receiving slot. Sparse: the descriptor is real and
    // the length is what kiss_fw_scan measures, so one byte past the end is
    // enough and eight megabytes of writes is not.
    memcpy(fx + 32 + 16, "98.0.0", 7);
    f = sd_fopen("kiss-signer-98.0.0.bin", "wb");
    if (f) {
      fwrite(fx, 1, sizeof fx, f);
      fseek(f, 0x800000 + 8192, SEEK_SET);
      fputc(0, f);
      fclose(f);
    }
    kiss_fw_ui_open(lv_screen_active(), NULL);
    pump(FW_SETTLE);
    save("/tmp/sim_fw_toobig.ppm");                 // a fact about this device
    must_show("fw/too big", tr(STR_G_FW_BIG_H));
    sd_unlink("kiss-signer-98.0.0.bin");

    // 4d. a .bin that is not an image at all. No magic, so the scan reads
    // every name and comes back with nothing it can judge.
    f = sd_fopen("kiss-signer-junk.bin", "wb");
    if (f) { fwrite("not an image at all", 1, 19, f); fclose(f); }
    kiss_fw_ui_open(lv_screen_active(), NULL);
    pump(FW_SETTLE);
    save("/tmp/sim_fw_notfirmware.ppm");            // not firmware
    must_show("fw/not firmware", tr(STR_G_FW_BAD_H));
    sd_unlink("kiss-signer-junk.bin");

    // 4d, and its opposite: a file that IS firmware, only not this device's.
    // A real, newer image built for the OTHER board parses and would verify,
    // and the scan refuses it on the descriptor's project name alone. The seam
    // is asked for a build that can check a signature, as it already is here,
    // because "cannot be checked" outranks every answer the card gives and
    // would photograph that screen instead.
    // Named per board rather than "not me, so the other one": with a third
    // board that pick would name a board at random.
#if defined(KISS_BOARD_GUITION)
#define SIM_OTHER_PROJECT "ws35_kiss_bringup"
#elif defined(KISS_BOARD_WS35)
#define SIM_OTHER_PROJECT "guition_kiss_bringup"
#elif defined(KISS_BOARD_JC1060)
#define SIM_OTHER_PROJECT "guition_kiss_bringup"
#elif defined(KISS_BOARD_WS5)
#define SIM_OTHER_PROJECT "guition_kiss_bringup"
#elif defined(KISS_BOARD_WS43)
#define SIM_OTHER_PROJECT "guition_kiss_bringup"
#else
#error "name another board's image for the wrong-device frame"
#endif
    memset(fx + 32 + 48, 0, 32);
    snprintf((char *)fx + 32 + 48, 32, "%s", SIM_OTHER_PROJECT);
    memcpy(fx + 32 + 16, "99.0.0", 7);
    f = sd_fopen("kiss-signer-other.bin", "wb");
    if (f) { fwrite(fx, 1, sizeof fx, f); fclose(f); }
    kiss_fw_test_set_available(WFW_OK);
    kiss_fw_ui_open(lv_screen_active(), NULL);
    pump(FW_SETTLE);
    save("/tmp/sim_fw_wrongdevice.ppm");            // built for the other device
    must_show("fw/wrong device", tr(STR_G_FW_WRONG_H));
    sd_unlink("kiss-signer-other.bin");
  }

  // 4e. a card with no image on it, which is not the same answer as no card.
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  save("/tmp/sim_fw_nofile.ppm");                   // nothing to install
  must_show("fw/no file", tr(STR_G_FW_NOFILE_H));

  // 5. no card at all: the same shape again, different left hand claim.

  platform_sd_test_set_present(0);
  kiss_fw_ui_open(lv_screen_active(), NULL);
  pump(FW_SETTLE);
  save("/tmp/sim_fw_nocard.ppm");
  platform_sd_test_set_present(1);
  kiss_fw_test_set_available(WFW_ERR_UNSIGNED);   // leave the seam as found

  // A sign screen that was replaced without being deleted stays parented under
  // its replacement, invisible, until a BACK peels the top one off and drops
  // the owner back on a transaction they already left. No saved frame shows it
  // -- the walk's own diff between a good build and a leaking one was byte
  // identical across all 177 frames -- so kiss_sign.c counts it instead and
  // this is where the count is answered.
  // The firmware screen and the idle auto-lock. Before kiss_fw_ui_close
  // existed, main.c's lock had no handle on this screen at all: it is parented
  // to the active screen rather than the wallet container the lock hides, so it
  // stayed lit on top of a locked device, and its BACK rebuilt Settings with
  // RECOVERY WORDS one row in -- words that unseal with the DEVICE key in KEEP
  // and SD modes, which locking does not wipe. Two facts, both required:
  // closing must drop the screen, and it must not hand control back the way
  // BACK does.
  {
    // Drain first. The hold on the rejected-install step above arms install_now
    // FW_LIT_MS later, and that timer was still pending here -- it fired inside
    // this block's own pump and rebuilt the screen through result_screen, which
    // reads exactly like the leak this is looking for. Settle before measuring.
    pump(200);
    kiss_fw_test_set_available(WFW_ERR_UNSIGNED);
    g_fw_done_fired = 0;
    kiss_fw_ui_open(lv_screen_active(), sim_fw_done_cb);
    pump(20);
    if (!kiss_fw_ui_active()) {
      printf("FAIL: fw screen not reported active while open\n");
      return 1;
    }
    kiss_fw_ui_close();                     // what the auto-lock branch calls
    pump(20);
    if (kiss_fw_ui_active()) {
      printf("FAIL: fw screen survived the auto-lock teardown\n");
      return 1;
    }
    if (g_fw_done_fired) {
      printf("FAIL: auto-lock teardown rebuilt Settings (done_cb fired %d)\n",
             g_fw_done_fired);
      return 1;
    }
    printf("ok: fw screen closes on lock without reopening settings\n");
  }

  // ---- step 14: RESTORE refusal, at the tail -----------------------------
  //
  // Step 7 now takes a clean restore through its single passphrase entry,
  // fingerprint, backup rehearsal, warning and home handoff. Re-enter here for
  // the complementary refusal: twelve copies of one word must never reach that
  // passphrase flow. The clean fixture after START OVER proves the refusal did
  // not strand the recovery keyboard.
  //
  // LAST in the walk. It stores a seed and opens a wallet, so anywhere
  // earlier it rewrites the state every later step stands on -- tried after
  // the wipe first, and step 10 came back with three dead taps.
  //
  // Entered through kiss_begin_setup() rather than by drawing KISS on the
  // game cover. That is the Settings > REPLACE WALLET door, it runs the same
  // wizard with the same setup_done_login callback -- which is the whole
  // point, since that callback is what chooses the passphrase flow -- and it
  // does not care what is on screen. kiss_lock() would not serve here: it
  // returns early unless a wallet is open, and at the tail none is.
  // The FIRMWARE screen above is closed but still parented, and must_show
  // walks the whole tree -- so without this the restore assertions pass while
  // every save() photographs firmware. Blunt, and correct for a tail step that
  // owns the rest of the run.
  // The walk cold-booted the indev at step 12 (kiss_ui_drop_indev_for_test),
  // and the passphrase keyboard is the one screen that needs it back -- without
  // this the login builds and every key press lands on nothing.
  kiss_ui_ensure_indev();
  lv_obj_clean(lv_screen_active()); pump(4);
  kiss_seed_wipe();
  kiss_seed_set_mode(WSEED_MODE_KEEP);
  pump(10);
  kiss_begin_setup(); pump(20);                     // the wizard, on demand
  // W_SETUP_T is the chooser's own title. W_NEW_T was the first needle here and
  // it passed in English for the wrong reason -- W_CHOOSE_NEW carries the same
  // words in English and different ones in French, so only French reported it.
  must_show("restore/chooser", tr(STR_W_SETUP_T));
  // A restore that carries nothing, FIRST -- it is the same door and it must
  // shut before the one that opens. Twelve of one word is the shape the blind
  // draw already blocks; on this path it stands in for "abandon" x11 + about,
  // which the walk used to type here and which the gate now refuses. The judge
  // and the index stub are both real enough for this: same prefix, same index,
  // twelve times.
  touch(218, 240); pump(3); release(); pump(4);     // RESTORE FROM WORDS
  touch(174, 144); pump(3); release(); pump(4);     // FLASH
  tap_str(STR_W_TYPE_MY_WORDS, 3, 4);               // TYPE MY SEED WORDS
  touch(218, 176); pump(3); release(); pump(4);     // 12 WORDS
  for (int i = 0; i < 12; i++) restore_word("g");   // the same word, twelve times
  pump(6);
  save("/tmp/sim_restore_degen.ppm");               // CHECK YOUR WORDS, flat bars
  must_show("restore/degen", tr(STR_W_CARDS_BLOCK_B));
  must_show("restore/degen names the rule", tr(STR_W_CARDS_SAME_S));
  must_not_show("restore/degen offers no way past", tr(STR_L_USE_ANYWAY));
  // One way off it, the same one a broken checksum gets: this IS that screen,
  // wearing its second reason. START OVER goes back to the keyboard rather
  // than the chooser, so the count screen is not walked through again.
  tap_str(STR_W_START_OVER, 3, 6);     // START OVER -> empty keyboard

  // ...and now the shared clean fixture opens. Its prefixes select twelve
  // distinct, well-spaced SIM_WORDS and are the same ones the end-to-end
  // restore and optional backup rehearsal already typed.
  for (size_t i = 0; i < sizeof SIM_12_PREFIXES / sizeof SIM_12_PREFIXES[0]; i++)
    restore_word(SIM_12_PREFIXES[i]);
  pump(30);
  save("/tmp/sim_restore_ppintro.ppm");
  must_show("restore/ppintro", tr(STR_L_PPINTRO_HEAD));
  // The action must not tell someone whose passphrase already exists to
  // invent one. CREATE PASSPHRASE is the new-seed wording and on this path is
  // an instruction into a different set of keys; TYPE IT is right for both,
  // which is what retired the branch.
  if (!act_for(STR_L_PP_TYPE_IT, "restore offers")) { /* counted */ }
  must_not_show("restore/no create verb", "CREATE PASSPHRASE");
  must_not_show("restore/words make no backup claim", tr(STR_L_PPINTRO_B_KEF));
  // The same intro after an encrypted backup opened, which no walk reaches:
  // the KEF door stops at its keyboard. Forced from the source the open
  // records, on a fresh intro in place of this one. Opening the backup gave
  // back seed words, and the paragraph must not let that read as the keys.
  {
    const int was_src = kiss_seed_source();
    kiss_seed_set_source(WSEED_SRC_KEF);
    lv_obj_clean(lv_screen_active()); pump(4);
    kiss_login_open_restore(NULL); pump(10);
    save("/tmp/sim_restore_ppintro_kef.ppm");
    must_show("restore/kef intro names what opened", tr(STR_L_PPINTRO_B_KEF));
    kiss_seed_set_source(was_src);
  }

  // This TAIL entry stops here deliberately. The keyboard past this action needs
  // a login teardown the tail of the walk cannot give -- kiss_login_open
  // returns early while kiss_ui_active(), so it builds nothing and the screen
  // goes blank. The full keyboard and commit path is covered at step 7, where
  // the first-boot lifecycle naturally supplies that teardown.
  //
  // The assertions that would have covered it were must_not_show(TYPE IT AGAIN)
  // and must_not_show(WEAK PASSPHRASE), and BOTH PASS ON A BLANK SCREEN. An
  // assertion that cannot fail is worse than none: it reports coverage of the
  // exact behaviour nobody checked. So they are gone rather than left green.
  //
  // What is covered HERE is real and rendered: the refusal, retry, passphrase
  // intro and its PASSPHRASE wording. Step 7 owns the single entry, fingerprint
  // and restored-wallet exit rather than implying them from this tail stop.
  {
    extern int g_sign_orphaned_screens;
    if (g_sign_orphaned_screens) {
      printf("FAIL: %d orphaned sign screen(s) left parented during the walk\n",
             g_sign_orphaned_screens);
      return 1;
    }
    printf("ok: no orphaned sign screens\n");
  }

  if (g_walk_fails) {
    printf("FAIL: %d missing fact(s) on a verify screen\n", g_walk_fails);
    return 1;
  }
  // The coverage gate's own proof. A count of zero says nothing unless the
  // check can still fire, which is the argument oc_selftest already makes for
  // WALL and ROLE. On request, build a screen and deliberately never save it;
  // the report below must then name it. C_OK is the title on purpose: it is a
  // action label everywhere else on the device, so no real stop can ever have
  // captured it and the self test cannot be satisfied by accident.
  if (getenv("SCREENCOVER_SELFTEST")) {
    wt_screen(lv_screen_active(), tr(STR_C_OK), NULL);
    lv_refr_now(NULL);        // built, drawn, and no save() follows it
  }

  // ---- screen coverage ----
  // Which screens this walk BUILT and never captured. Those are the ones every
  // layout gate has been silently skipping: overlapcheck asks its seven
  // questions per STOP, so a screen with no stop is a screen nobody has ever
  // asked about. Reported, not fatal, and the number is meant to go to zero.
  {
    int un[64];
    int n = wt_sim_uncaptured(un, (int)(sizeof un / sizeof un[0]));
    int shown = n < (int)(sizeof un / sizeof un[0]) ? n : (int)(sizeof un / sizeof un[0]);
    printf("\nscreen coverage: %d built and never captured\n", n);
    for (int i = 0; i < shown; i++)
      printf("  UNCHECKED  \"%s\"\n", wt_sim_title_key(un[i]));
    if (n > shown) printf("  ... and %d more\n", n - shown);

    // The machine readable half, for tools/check_screen_coverage.py: which
    // titles were built AT ALL. A screen the walk never opens is invisible to
    // the count above, and that is the state whatseed was in.
    if (getenv("SCREENCOVER_LIST")) {
      int b[STR_N];
      int m = wt_sim_built(b, (int)(sizeof b / sizeof b[0]));
      for (int i = 0; i < m; i++) printf("BUILT\t%s\n", wt_sim_title_key(b[i]));
    }
  }

  // LVGL heap watermark, at the END of the walk. The pool is 128K (matching
  // the device), and a failed lv_malloc during rendering is an LVGL assert,
  // which on the device is an infinite loop -- the i18n picker was the first
  // thing to blow the old 64K pool. This sample used to sit mid-walk, before
  // the firmware auto-lock teardown checks and the orphaned-screen count, so
  // it under-reported the peak by every screen those built.
  //
  // max_used is a true high-water mark. frag_pct is NOT: it is computed at
  // call time, so it says only how the pool looked at this instant, which is
  // why run_overlapcheck.sh ratchets the first and ignores the second.
  {
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    printf("[lvheap] total %u used %u max_used %u frag %u%%\n",
           (unsigned)mon.total_size, (unsigned)(mon.total_size - mon.free_size),
           (unsigned)mon.max_used, (unsigned)mon.frag_pct);
  }

  printf("sim done\n");
#ifdef OVERLAPCHECK
  return oc_report();
#else
  return 0;
#endif
}
