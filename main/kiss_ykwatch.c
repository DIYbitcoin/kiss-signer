// The YubiKey watch. See kiss_ykwatch.h.
#include "kiss_ykwatch.h"

#include <string.h>

#include "kiss_duress.h"
#include "kiss_wipe.h"

static volatile kiss_yw_state s_state = YW_IDLE;
static volatile int s_detail;
// Proof that this session may change the YubiKey setting: the owner's
// YubiKey answered, or the passphrase backup matched. Ends at lock.
static volatile bool s_proof;

kiss_yw_state kiss_ykwatch_state(void) { return s_state; }
int kiss_ykwatch_detail(void) { return s_detail; }
void kiss_ykwatch_forget_proof(void) { s_proof = false; }

static bool proof_needed(void)
{
    return kiss_duress_key_mode() != WDK_OFF && !s_proof;
}

bool kiss_ykwatch_allow_by_xpub(const char *xpub)
{
    kiss_duress_key_t rec;
    if (kiss_duress_key_get(&rec) != 0) {
        // A record that is there but will not read cannot check a
        // passphrase, and it still makes the word open the decoy. Only a
        // flash fault or a flash write makes one, and a flash write could
        // erase it anyway, so any passphrase backup may remove it rather
        // than leave the owner with a real signer only a wipe reaches.
        if (kiss_duress_key_mode() == WDK_OFF)
            return false;
        s_proof = true;
        return true;
    }
    bool ok = kiss_duress_key_xpub_ok(&rec, xpub);
    kiss_wipe(&rec, sizeof rec);
    if (ok) s_proof = true;
    return ok;
}

#ifdef SIMULATOR
// ---- the simulator: states on demand, nothing behind them ----
void kiss_ykwatch_sim_set(kiss_yw_state st, int detail)
{
    s_detail = detail;
    s_state = st;
    if (st == YW_DONE && detail == 1) s_proof = true;
}
void kiss_ykwatch_game(bool shown) { (void)shown; }
void kiss_ykwatch_enrol(const char *xpub)
{
    (void)xpub;
    if (proof_needed()) { s_detail = YW_E_PROOF; s_state = YW_FAILED; return; }
    s_detail = 0;
    s_state = YW_LOOKING;
}
void kiss_ykwatch_check(void) { s_detail = 0; s_state = YW_LOOKING; }
void kiss_ykwatch_remove(void)
{
    if (!s_proof) { s_detail = YW_E_PROOF; s_state = YW_FAILED; return; }
    (void)kiss_duress_key_set(WDK_OFF, NULL);
    s_detail = 0;
    s_state = YW_DONE;
}
void kiss_ykwatch_cancel(void) { s_detail = 0; s_state = YW_IDLE; }

#else
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "kiss_crypto.h"     // kiss_trng_fill
#include "kiss_fido.h"
#include "kiss_p256.h"
#include "kiss_usbcard.h"

_Static_assert(WDK_CRED_MAX == FIDO_CRED_MAX, "record holds any credential");
_Static_assert(WDK_CRED_MIN == FIDO_CRED_MIN, "record refuses what fido does");

static const char *TAG = "ykwatch";

enum { CMD_NONE, CMD_GAME_ON, CMD_GAME_OFF, CMD_ENROL, CMD_CHECK, CMD_REMOVE,
       CMD_CANCEL };

static TaskHandle_t s_task;
static SemaphoreHandle_t s_lock;
static volatile int s_cmd;
static volatile bool s_game;            // the watch is on
static char s_xpub[128];

static void set(kiss_yw_state st, int detail)
{
    s_detail = detail;
    s_state = st;
}

static void post(int cmd)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cmd = cmd;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
}

static int take(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int c = s_cmd;
    s_cmd = CMD_NONE;
    xSemaphoreGive(s_lock);
    return c;
}

// While the key blinks for a touch: stop when a new command comes in, or,
// on the game screen, when the game goes away.
static bool steps_go_on(void) { return s_cmd == CMD_NONE; }
static bool watch_goes_on(void) { return s_game && s_cmd == CMD_NONE; }
static void sleep_ms(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }

static const kiss_fido_io IO_STEPS = { kiss_usbcard_xfer, NULL, kiss_trng_fill,
                                       kiss_p256_ecdh, steps_go_on, sleep_ms };
static const kiss_fido_io IO_WATCH = { kiss_usbcard_xfer, NULL, kiss_trng_fill,
                                       kiss_p256_ecdh, watch_goes_on, sleep_ms };

static int yw_error(int fido_rc)
{
    switch (fido_rc) {
    case FIDO_ERR_IO:       return YW_E_GONE;
    case FIDO_ERR_NOT_FIDO: return YW_E_NOT_YUBIKEY;
    case FIDO_ERR_NO_HMAC:  return YW_E_NO_HMAC;
    case FIDO_ERR_PIN:      return YW_E_PIN;
    case FIDO_ERR_TOUCH:    return YW_E_TOUCH;
    default:                return YW_E_REPLY;
    }
}

// A key plugged in and its FIDO part selected, or an error. Waits until one
// arrives or a new command comes.
static int find_yubikey(void)
{
    if (kiss_usbcard_start() != USBCARD_OK)
        return YW_E_USB;
    for (;;) {
        if (s_cmd != CMD_NONE)
            return -1;                    // cancelled or replaced
        int rc = kiss_usbcard_wait_reader(500);
        if (rc == USBCARD_NOT_CCID)
            return YW_E_NOT_YUBIKEY;
        if (rc != USBCARD_OK)
            continue;
        rc = kiss_usbcard_card_on();
        if (rc != USBCARD_OK) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        rc = kiss_fido_select(&IO_STEPS);
        if (rc == FIDO_OK) return 0;
        kiss_usbcard_card_off();
        return yw_error(rc);
    }
}

// Ask the plugged in, selected key the stored salt (one touch). FIDO_OK and
// *match when it answered; *match true only when it is the owner's.
static int ask_record(const kiss_fido_io *io, const kiss_duress_key_t *rec,
                      bool *match)
{
    uint8_t ans[FIDO_ANSWER_LEN];
    *match = false;
    int rc = kiss_fido_answer(io, rec->cred, rec->cred_len, rec->hsalt, ans);
    if (rc == FIDO_OK)
        *match = kiss_duress_key_answer_ok(rec, ans);
    kiss_wipe(ans, sizeof ans);
    return rc;
}

static void do_enrol(void)
{
    if (proof_needed()) { set(YW_FAILED, YW_E_PROOF); return; }
    set(YW_LOOKING, 0);
    int rc = find_yubikey();
    if (rc < 0) return;
    if (rc) { set(YW_FAILED, rc); return; }
    set(YW_WORKING, 0);

    uint8_t cred[FIDO_CRED_MAX], hsalt[FIDO_SALT_LEN], ans[FIDO_ANSWER_LEN];
    size_t cl = 0;
    kiss_duress_key_t rec;
    int err = 0;
    kiss_trng_fill(hsalt, sizeof hsalt);
    rc = kiss_fido_make(&IO_STEPS, cred, &cl);           // touch one
    if (rc == FIDO_OK)
        rc = kiss_fido_answer(&IO_STEPS, cred, cl, hsalt, ans);   // touch two
    if (rc == FIDO_ERR_CANCEL) {
        err = -1;
    } else if (rc != FIDO_OK) {
        err = yw_error(rc);
    } else if (kiss_duress_key_make(&rec, cred, cl, hsalt, ans, s_xpub,
                                    kiss_trng_fill) != 0 ||
               kiss_duress_key_set(WDK_ON, &rec) != 0) {
        err = YW_E_SAVE;
    }
    kiss_wipe(ans, sizeof ans);
    kiss_wipe(hsalt, sizeof hsalt);
    kiss_wipe(cred, sizeof cred);
    kiss_wipe(&rec, sizeof rec);
    kiss_wipe(s_xpub, sizeof s_xpub);
    kiss_usbcard_card_off();
    if (err < 0) return;                  // cancelled: the canceller set IDLE
    if (err) { set(YW_FAILED, err); return; }
    s_proof = true;                       // the owner just proved it
    set(YW_DONE, 1);
}

static void do_check(void)
{
    set(YW_LOOKING, 0);
    int rc = find_yubikey();
    if (rc < 0) return;
    if (rc) { set(YW_FAILED, rc); return; }
    set(YW_WORKING, 0);
    kiss_duress_key_t rec;
    bool ok = false;
    rc = kiss_duress_key_get(&rec) == 0 ? ask_record(&IO_STEPS, &rec, &ok)
                                        : FIDO_OK;
    kiss_wipe(&rec, sizeof rec);
    kiss_usbcard_card_off();
    if (rc == FIDO_ERR_CANCEL) return;
    // Another key does not know the credential at all: that is a plain "not
    // the owner's", not an error.
    if (rc != FIDO_OK && rc != FIDO_ERR_NOT_MINE) { set(YW_FAILED, yw_error(rc)); return; }
    if (ok) s_proof = true;
    set(YW_DONE, ok ? 1 : 0);
}

static void do_remove(void)
{
    if (!s_proof) { set(YW_FAILED, YW_E_PROOF); return; }
    set(YW_WORKING, 0);
    if (kiss_duress_key_set(WDK_OFF, NULL) == 0) set(YW_DONE, 0);
    else set(YW_FAILED, YW_E_SAVE);
}

// One look while the game is up: is the owner's key plugged in, touched and
// answering? Returns after it answered and was unplugged again, when a
// command arrives, or after a short wait with nothing plugged in. A key
// nobody touched is asked again, so it keeps blinking until touched or
// pulled out.
static void watch_once(void)
{
    if (kiss_duress_key_mode() == WDK_OFF || kiss_usbcard_start() != USBCARD_OK) {
        kiss_duress_key_seen(false);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        return;
    }
    if (kiss_usbcard_wait_reader(300) != USBCARD_OK ||
        kiss_usbcard_card_on() != USBCARD_OK) {
        kiss_duress_key_seen(false);
        return;
    }
    kiss_duress_key_t rec;
    bool ok = false;
    int rc = FIDO_ERR_NOT_FIDO;
    if (kiss_duress_key_get(&rec) == 0 && kiss_fido_select(&IO_WATCH) == FIDO_OK)
        rc = ask_record(&IO_WATCH, &rec, &ok);
    kiss_wipe(&rec, sizeof rec);
    kiss_duress_key_seen(ok);
    if (rc == FIDO_ERR_TOUCH) {           // not touched yet: ask again
        kiss_usbcard_card_off();
        return;
    }
    ESP_LOGI(TAG, "a device on the port: %s", ok ? "the owner's" : "no match");
    // Hold the answer while it stays plugged in; drop it the moment it goes.
    while (s_game && s_cmd == CMD_NONE && kiss_usbcard_card_present())
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
    kiss_duress_key_seen(false);
    kiss_usbcard_card_off();
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_game && s_cmd == CMD_NONE) {
            watch_once();
        } else if (s_cmd == CMD_NONE) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        int cmd = take();
        switch (cmd) {
        case CMD_GAME_ON:  s_game = true; break;
        case CMD_GAME_OFF: s_game = false; kiss_duress_key_seen(false); break;
        case CMD_ENROL:    s_game = false; do_enrol(); break;
        case CMD_CHECK:    s_game = false; do_check(); break;
        case CMD_REMOVE:   s_game = false; do_remove(); break;
        case CMD_CANCEL:   kiss_usbcard_card_off(); set(YW_IDLE, 0); break;
        default:           break;
        }
    }
}

static bool ensure_task(void)
{
    if (s_task)
        return true;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
        return false;
    // CPU1, below the UI: the watch only has to beat a hand drawing a word.
    return xTaskCreatePinnedToCore(worker, "kissyk", 6144, NULL, 3, &s_task,
                                   1) == pdPASS;
}

void kiss_ykwatch_game(bool shown)
{
    if (!shown) {
        kiss_duress_key_seen(false);
        if (s_task) post(CMD_GAME_OFF);
        return;
    }
    // Nothing asked for: the USB host is never started, the port stays dead.
    if (kiss_duress_key_mode() == WDK_OFF)
        return;
    if (ensure_task())
        post(CMD_GAME_ON);
}

void kiss_ykwatch_enrol(const char *xpub)
{
    if (!xpub || strlen(xpub) >= sizeof s_xpub) {
        set(YW_FAILED, YW_E_SAVE);
        return;
    }
    if (!ensure_task()) { set(YW_FAILED, YW_E_USB); return; }
    memset(s_xpub, 0, sizeof s_xpub);
    memcpy(s_xpub, xpub, strlen(xpub));
    set(YW_LOOKING, 0);
    post(CMD_ENROL);
}

void kiss_ykwatch_check(void)
{
    if (!ensure_task()) { set(YW_FAILED, YW_E_USB); return; }
    set(YW_LOOKING, 0);
    post(CMD_CHECK);
}

void kiss_ykwatch_remove(void)
{
    if (!ensure_task()) { set(YW_FAILED, YW_E_USB); return; }
    set(YW_WORKING, 0);
    post(CMD_REMOVE);
}

void kiss_ykwatch_cancel(void)
{
    if (!s_task) { set(YW_IDLE, 0); return; }
    post(CMD_CANCEL);
}
#endif
