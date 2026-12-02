// The card worker. See kiss_cardtask.h.
#include "kiss_cardtask.h"

#include <string.h>

#include "kiss_wipe.h"

static volatile kiss_ct_state s_state = CT_IDLE;
static volatile int s_detail;
static volatile size_t s_signed_len;
static volatile int s_kind = CT_SATOCHIP;

void kiss_cardtask_set_kind(int kind)
{
    s_kind = kind == CT_SEEDKEEPER ? CT_SEEDKEEPER : CT_SATOCHIP;
}
int kiss_cardtask_kind(void) { return s_kind; }

kiss_ct_state kiss_cardtask_state(void) { return s_state; }
int kiss_cardtask_detail(void) { return s_detail; }
size_t kiss_cardtask_signed_len(void) { return s_signed_len; }

#ifdef SIMULATOR
// ---- the simulator: states on demand, nothing behind them ----
void kiss_cardtask_sim_set(kiss_ct_state st, int detail)
{
    s_detail = detail;
    s_state = st;
}
void kiss_cardtask_begin(void) { s_detail = 0; s_state = CT_FIND_READER; }
void kiss_cardtask_pin(const char *pin, size_t len)
{
    (void)pin; (void)len;
    s_detail = 0;
    s_state = CT_UNLOCKING;
}
void kiss_cardtask_sign(uint8_t *out, size_t cap)
{
    (void)out; (void)cap;
    s_detail = -1;
    s_state = CT_SIGNED;
}
static char s_sim_buf[256];
void kiss_cardtask_cancel(void)
{
    memset(s_sim_buf, 0, sizeof s_sim_buf);
    s_detail = 0;
    s_state = CT_IDLE;
}
bool kiss_cardtask_busy(void) { return false; }

static bool s_sim_known, s_sim_fail;
bool kiss_cardtask_sim_remembered(void) { return s_sim_known; }
void kiss_cardtask_sim_fail_save(void) { s_sim_fail = true; }
int kiss_cardtask_remember(void)
{
    if (s_state != CT_READY || !(s_detail & CT_R_NEW))
        return -1;
    if (s_sim_fail) { s_sim_fail = false; return -1; }
    s_sim_known = true;
    s_detail = 0;                        // as the device: no longer new
    return 0;
}
int kiss_cardtask_forget_card(void) { s_sim_known = false; return 0; }

static const char *const *s_sim_labels;
static int s_sim_n;
static const char *s_sim_words;
void kiss_cardtask_sim_seeds(const char *const *labels, int n, const char *words)
{
    s_sim_labels = labels;
    s_sim_n = n;
    s_sim_words = words;
}
int kiss_cardtask_seed_count(void)
{
    return s_state == CT_READY && s_kind == CT_SEEDKEEPER ? s_sim_n : 0;
}
const char *kiss_cardtask_seed_label(int i)
{
    return i >= 0 && i < kiss_cardtask_seed_count() ? s_sim_labels[i] : NULL;
}
void kiss_cardtask_load(int i)
{
    if (i < 0 || i >= kiss_cardtask_seed_count())
        return;
    int rc = -1;
    if (s_sim_words && strlen(s_sim_words) < sizeof s_sim_buf) {
        strcpy(s_sim_buf, s_sim_words);
        rc = 0;
    }
    s_detail = rc;
    s_state = CT_LOADED;
}
int kiss_cardtask_take_words(char *out, size_t cap)
{
    if (s_state != CT_LOADED || s_detail != 0 || !out || !s_sim_buf[0] ||
        strlen(s_sim_buf) >= cap)
        return -1;
    strcpy(out, s_sim_buf);
    memset(s_sim_buf, 0, sizeof s_sim_buf);
    return 0;
}

#else
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "kiss_cardwallet.h"
#include "kiss_crypto.h"
#include "kiss_psbt.h"
#include "kiss_satocard.h"
#include "kiss_usbcard.h"

enum { CMD_NONE, CMD_BEGIN, CMD_PIN, CMD_SIGN, CMD_CANCEL, CMD_LOAD, CMD_REMEMBER };

static TaskHandle_t s_task;
static SemaphoreHandle_t s_lock;
static volatile int s_cmd;
static char s_pin[17];
static size_t s_pin_len;
static uint8_t *s_out;
static size_t s_out_cap;
// The seed words read off a SeedKeeper: the worker's own, handed over once
// by kiss_cardtask_take_words and wiped by close_all.
static char s_words[256];
static int s_load_i;
static volatile int s_remember_rc;
static SemaphoreHandle_t s_saved;        // given when a CMD_REMEMBER is done

static void set(kiss_ct_state st, int detail)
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

static int card_error(int sc_rc)
{
    switch (sc_rc) {
    case SC_ERR_IO:          return CT_E_GONE;
    case SC_ERR_NOT_APPLET:  return CT_E_NOT_SATOCHIP;
    case SC_ERR_SETUP:       return CT_E_BLANK;
    case SC_ERR_BLOCKED:     return CT_E_BLOCKED;
    case SC_ERR_NOT_GENUINE: return CT_E_NOT_GENUINE;
    case SC_ERR_DENIED:      return CT_E_TWO_FA;
    case SC_ERR_OTHER_CARD:  return CT_E_OTHER_CARD;
    case SC_ERR_STORE_CARD:  return CT_E_STORE_CARD;
    default:                 return CT_E_CARD;
    }
}

static void close_all(void)
{
    kiss_wipe(s_words, sizeof s_words);
    kiss_cardwallet_close();
    kiss_usbcard_card_off();
}

static void progress(int done, int total)
{
    (void)total;
    s_detail = done;
}

// Look for a reader and a card until one connects or a new command comes.
static void find_and_connect(void)
{
    close_all();
    if (kiss_usbcard_start() != USBCARD_OK) {
        set(CT_FAILED, CT_E_CARD);
        return;
    }
    set(CT_FIND_READER, 0);
    for (;;) {
        if (s_cmd != CMD_NONE)
            return;                          // cancelled or restarted
        int rc = kiss_usbcard_wait_reader(500);
        if (rc == USBCARD_NOT_CCID) {
            set(CT_FAILED, CT_E_NOT_CCID);
            return;
        }
        if (rc != USBCARD_OK) {
            set(CT_FIND_READER, 0);
            continue;
        }
        rc = kiss_usbcard_card_on();
        if (rc == USBCARD_NO_CARD || rc == USBCARD_NO_READER) {
            set(rc == USBCARD_NO_CARD ? CT_FIND_CARD : CT_FIND_READER, 0);
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        if (rc != USBCARD_OK) {
            set(CT_FAILED, CT_E_CARD);
            return;
        }
        set(CT_CONNECTING, 0);
        int tries = 0;
        rc = kiss_cardwallet_connect_as(s_kind == CT_SEEDKEEPER ? SC_APPLET_SEEDKEEPER
                                                                : SC_APPLET_SATOCHIP,
                                        kiss_usbcard_xfer, NULL, kiss_trng_fill, &tries);
        if (rc != SC_OK) {
            close_all();
            set(CT_FAILED, card_error(rc));
            return;
        }
        if (kiss_cardwallet_needs_2fa()) {
            close_all();
            set(CT_FAILED, CT_E_TWO_FA);
            return;
        }
        set(tries == 0 ? CT_FAILED : CT_NEED_PIN, tries == 0 ? CT_E_BLOCKED : tries);
        return;
    }
}

static void unlock(void)
{
    set(CT_UNLOCKING, 0);
    int tries = -1;
    int rc = kiss_cardwallet_unlock(s_pin, s_pin_len, &tries, progress);
    kiss_wipe(s_pin, sizeof s_pin);
    s_pin_len = 0;
    if (rc == SC_OK)
        set(CT_READY, kiss_cardwallet_is_new() ? CT_R_NEW : 0);
    else if (rc == SC_ERR_PIN)
        set(CT_NEED_PIN, tries);
    else {
        close_all();
        set(CT_FAILED, card_error(rc));
    }
}

static void sign(void)
{
    set(CT_SIGNING, 0);
    size_t n = 0;
    int rc = kiss_psbt_sign(s_out, s_out_cap, &n);
    s_signed_len = rc == 0 ? n : 0;
    set(CT_SIGNED, rc);
}

static void load(void)
{
    int rc = kiss_cardwallet_load_seed(s_load_i, s_words, sizeof s_words);
    set(CT_LOADED, rc);
}

// USE THIS CARD, on the worker, so the card cannot be closed under the save.
static void remember(void)
{
    s_remember_rc = (s_state == CT_READY && (s_detail & CT_R_NEW))
                  ? kiss_cardwallet_remember() : -1;
    if (s_remember_rc == 0)
        set(CT_READY, 0);
    xSemaphoreGive(s_saved);
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        // Idle with a card wallet open: wake every second to check the card
        // is still there. Otherwise sleep until the UI asks for something.
        bool watching = s_state == CT_READY || s_state == CT_SIGNED;
        ulTaskNotifyTake(pdTRUE, watching ? pdMS_TO_TICKS(1000) : portMAX_DELAY);
        int cmd = take();
        if (cmd != CMD_PIN && cmd != CMD_NONE)
            kiss_wipe(s_pin, sizeof s_pin);  // a PIN no command will use
        if (cmd == CMD_NONE) {
            if ((s_state == CT_READY || s_state == CT_SIGNED) &&
                !kiss_usbcard_card_present()) {
                close_all();
                set(CT_REMOVED, 0);
            }
            continue;
        }
        switch (cmd) {
        case CMD_BEGIN:  find_and_connect(); break;
        // The UI moved the state on as it posted these (kiss_cardtask_pin,
        // kiss_cardtask_sign), so that is the state they arrive in.
        case CMD_PIN:
            if (s_state == CT_UNLOCKING) unlock();
            else kiss_wipe(s_pin, sizeof s_pin);
            break;
        case CMD_SIGN:   if (s_state == CT_SIGNING) sign(); break;
        case CMD_REMEMBER: remember(); break;
        case CMD_CANCEL: close_all(); set(CT_IDLE, 0); break;
        case CMD_LOAD:   if (s_state == CT_LOADING) load(); break;
        default:         break;
        }
        // a command that arrived while that one ran is picked up next round
        if (s_cmd != CMD_NONE)
            xTaskNotifyGive(s_task);
    }
}

static bool ensure_task(void)
{
    if (s_task)
        return true;
    s_lock = xSemaphoreCreateMutex();
    s_saved = xSemaphoreCreateBinary();
    if (!s_lock || !s_saved)
        return false;
    // CPU1, at the UI task's priority, the way prep_task runs: real overlap
    // with the display rather than time sliced against it.
    return xTaskCreatePinnedToCore(worker, "kisscard", 8192, NULL,
                                   uxTaskPriorityGet(NULL), &s_task, 1) == pdPASS;
}

void kiss_cardtask_begin(void)
{
    if (!ensure_task()) {
        set(CT_FAILED, CT_E_CARD);
        return;
    }
    set(CT_FIND_READER, 0);
    post(CMD_BEGIN);
}

void kiss_cardtask_pin(const char *pin, size_t len)
{
    if (!s_task || s_state != CT_NEED_PIN || len >= sizeof s_pin)
        return;
    memcpy(s_pin, pin, len);
    s_pin_len = len;
    set(CT_UNLOCKING, 0);
    post(CMD_PIN);
}

void kiss_cardtask_sign(uint8_t *out, size_t cap)
{
    if (!s_task || (s_state != CT_READY && s_state != CT_SIGNED))
        return;
    s_out = out;
    s_out_cap = cap;
    s_signed_len = 0;
    set(CT_SIGNING, 0);
    post(CMD_SIGN);
}

void kiss_cardtask_cancel(void)
{
    if (!s_task) {
        set(CT_IDLE, 0);
        return;
    }
    post(CMD_CANCEL);
}

bool kiss_cardtask_busy(void)
{
    return s_state == CT_SIGNING || s_state == CT_UNLOCKING ||
           s_state == CT_CONNECTING || s_state == CT_LOADING;
}

// The list was read at unlock; while the worker sits in CT_READY it only
// polls the reader for the card's presence.
int kiss_cardtask_seed_count(void)
{
    return s_state == CT_READY ? kiss_cardwallet_seed_count() : 0;
}

const char *kiss_cardtask_seed_label(int i)
{
    return s_state == CT_READY ? kiss_cardwallet_seed_label(i) : NULL;
}

void kiss_cardtask_load(int i)
{
    if (!s_task || s_state != CT_READY || i < 0 ||
        i >= kiss_cardwallet_seed_count())
        return;
    s_load_i = i;
    set(CT_LOADING, 0);
    post(CMD_LOAD);
}

// Done by the worker: its presence poll closes the wallet when the card is
// pulled, and the key saved must be the one of the card the owner confirmed.
// The UI waits for it, which is one NVS write.
int kiss_cardtask_remember(void)
{
    if (!s_task || s_state != CT_READY || !(s_detail & CT_R_NEW))
        return -1;
    (void)xSemaphoreTake(s_saved, 0);    // drop a stale give
    s_remember_rc = -1;
    post(CMD_REMEMBER);
    if (xSemaphoreTake(s_saved, pdMS_TO_TICKS(5000)) != pdTRUE)
        return -1;
    return s_remember_rc;
}

// In CT_LOADED the worker is idle (it polls only in READY and SIGNED), so
// the buffer is not written while it is copied.
int kiss_cardtask_take_words(char *out, size_t cap)
{
    size_t n = strlen(s_words);
    if (s_state != CT_LOADED || s_detail != 0 || !out || !n || n >= cap)
        return -1;
    memcpy(out, s_words, n + 1);
    kiss_wipe(s_words, sizeof s_words);
    return 0;
}

// The worker is idle or stopped when the UI asks (the refusal screen), and
// this touches only the stored key.
int kiss_cardtask_forget_card(void)
{
    return kiss_cardwallet_forget_card_as(s_kind == CT_SEEDKEEPER ? SC_APPLET_SEEDKEEPER
                                                                  : SC_APPLET_SATOCHIP);
}
#endif
