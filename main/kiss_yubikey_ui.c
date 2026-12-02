// The YUBIKEY screens. See kiss_yubikey_ui.h.
#include "kiss_yubikey_ui.h"

#include <stdint.h>
#include <string.h>

#include "i18n.h"
#include "kiss_crypto.h"
#include "kiss_duress.h"
#include "kiss_duress_ui.h"
#include "kiss_theme.h"
#include "kiss_ui.h"
#include "kiss_wipe.h"
#include "kiss_ykwatch.h"

enum { YS_PLUG, YS_MODE, YS_TAP, YS_SET, YS_YOURS, YS_NOT_YOURS, YS_FAIL,
       YS_OFFING };

static lv_obj_t *s_scr, *s_parent;
static void (*s_done)(void);
static lv_timer_t *s_poll;
static int s_pending = -1;
static int s_fail;               // YW_E_* on YS_FAIL
static int s_step = -1;          // the screen whose step the poll is waiting on

static void build(int st);

// The same deferral kiss_duress_ui.c uses, for the same reason: a screen
// built inside the tap that asked for it receives that tap's release.
static void build_async_cb(void *ud)
{
    (void)ud;
    int st = s_pending;
    s_pending = -1;
    if (st >= 0) build(st);
}

static void show(int st)
{
    if (s_pending >= 0) return;
    s_pending = st;
    lv_async_call(build_async_cb, NULL);
}

static void poll_stop(void)
{
    if (s_poll) { lv_timer_delete(s_poll); s_poll = NULL; }
}

static void close_all(void)
{
    poll_stop();
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
}

static void finish(void)
{
    void (*cb)(void) = s_done;
    s_done = NULL;
    s_pending = -1;
    kiss_ykwatch_cancel();
    close_all();
    if (cb) cb();
}

void kiss_yubikey_ui_lock_close(void)
{
    s_done = NULL;
    s_pending = -1;
    kiss_ykwatch_cancel();
    close_all();
}

bool kiss_yubikey_ui_active(void) { return s_scr != NULL || s_pending >= 0; }

static void exit_cb(lv_event_t *e) { (void)e; finish(); }
static void again_cb(lv_event_t *e) { (void)e; show(YS_PLUG); }

// The decoy has nothing a YubiKey could guard, and saying so is what an
// owner with no passphrase sees too: the WAYS IN screen for exactly that.
static void to_nopass(void)
{
    void (*done)(void) = s_done;
    s_done = NULL;
    s_pending = -1;
    kiss_ykwatch_cancel();
    close_all();
    kiss_duress_ui_open_nopass(s_parent, done);
}

// ---- the passphrase backup ----

static int backup_check(const char *pass, size_t len)
{
    char buf[257];
    char xpub[128];
    if (len == 0 || len >= sizeof buf) return -1;
    memcpy(buf, pass, len);
    buf[len] = 0;
    bool ok = kiss_session_prepare(buf) == 0 &&
              kiss_session_prepared_xpub(xpub, sizeof xpub) == 0 &&
              kiss_ykwatch_allow_by_xpub(xpub);
    kiss_session_discard_prepared();
    kiss_wipe(buf, sizeof buf);
    kiss_wipe(xpub, sizeof xpub);
    return ok ? 0 : -1;
}

static void backup_done(void) { show(YS_YOURS); }
static void backup_cancel(void) { show(YS_PLUG); }

static void backup_cb(lv_event_t *e)
{
    (void)e;
    kiss_ykwatch_cancel();
    close_all();
    kiss_ui_session_verify_pass_open(backup_check, backup_done, backup_cancel);
}

// ---- the steps ----

static void poll_cb(lv_timer_t *t)
{
    (void)t;
    kiss_yw_state st = kiss_ykwatch_state();
    int d = kiss_ykwatch_detail();
    if (st == YW_FAILED) {
        poll_stop();
        s_fail = d;
        show(YS_FAIL);
        return;
    }
    if (st != YW_DONE) return;
    poll_stop();
    if (s_step == YS_OFFING) { finish(); return; }
    if (s_step == YS_TAP) { show(d == 1 ? YS_SET : YS_FAIL); return; }
    if (d == 1) { show(YS_YOURS); return; }
    // Not the owner's key, or none is set. In the decoy both read as the
    // decoy's own screen; in the real signer, no key set means set one up.
    if (kiss_session_decoy()) { to_nopass(); return; }
    show(kiss_duress_key_mode() == WDK_OFF ? YS_MODE : YS_NOT_YOURS);
}

static void poll_start(void)
{
    poll_stop();
    s_poll = lv_timer_create(poll_cb, 150, NULL);
}

static void enrol(int mode)
{
    char xpub[128];
    if (kiss_session_xpub(xpub, sizeof xpub) != 0) {
        s_fail = YW_E_SAVE;
        show(YS_FAIL);
        return;
    }
    kiss_ykwatch_enrol(xpub, mode);
    kiss_wipe(xpub, sizeof xpub);
    show(YS_TAP);
}

static void mode_cb(lv_event_t *e)
{
    enrol((int)(intptr_t)lv_event_get_user_data(e));
}

static void replace_cb(lv_event_t *e) { (void)e; show(YS_MODE); }

static void off_cb(lv_event_t *e)
{
    (void)e;
    kiss_ykwatch_remove();
    show(YS_OFFING);
}

static uint16_t fail_text(int err)
{
    switch (err) {
    case YW_E_NOT_YUBIKEY: return STR_YK_E_NOT_FIDO;
    case YW_E_PIN:         return STR_YK_E_PIN;
    case YW_E_NO_HMAC:     return STR_YK_E_OLD;
    case YW_E_TOUCH:       return STR_YK_E_TOUCH;
    case YW_E_GONE:        return STR_YK_E_GONE;
    default:               return STR_YK_E_OTHER;
    }
}

static lv_obj_t *not_now(void)
{
    return wt_arrow_action(s_scr, tr(STR_GD_SKIP), true, false, WT_EXIT_X,
                           WT_ACTION_Y, SX(140), true, exit_cb, NULL);
}

static void build(int st)
{
    poll_stop();
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
    s_step = st;
    switch (st) {
    case YS_PLUG:
        // The same screen every time, set or not, real signer or decoy.
        s_scr = wt_screen(s_parent, tr(STR_YK_ROW), tr(STR_YK_PLUG_S));
        wt_chrome_head(s_scr);
        wt_arrow_action(s_scr, tr(STR_YK_BACKUP_BTN), false, false, WT_ACT_X,
                        WT_ACTION_Y, SX(380), false, backup_cb, NULL);
        not_now();
        kiss_ykwatch_check();
        poll_start();
        break;
    case YS_MODE: {
        s_scr = wt_screen(s_parent, tr(STR_YK_MODE_T), tr(STR_YK_MODE_S));
        wt_chrome_head(s_scr);
        lv_obj_t *a = wt_word_action(s_scr, WT_ICON_ARR_R, tr(STR_YK_MODE_ALONE),
                                     false, WT_INK, false, mode_cb,
                                     (void *)(intptr_t)WDK_ALONE);
        lv_obj_set_pos(a, SX(48), SY(150));
        lv_obj_t *b = wt_word_action(s_scr, WT_ICON_ARR_R, tr(STR_YK_MODE_BOTH),
                                     false, WT_INK, false, mode_cb,
                                     (void *)(intptr_t)WDK_WITH_SWIPE);
        lv_obj_set_pos(b, SX(48), SY(230));
        not_now();
        break;
    }
    case YS_TAP:
        s_scr = wt_screen(s_parent, tr(STR_YK_TAP_T), tr(STR_YK_TAP_S));
        wt_chrome_head(s_scr);
        wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, exit_cb, NULL);
        poll_start();
        break;
    case YS_SET:
        s_scr = wt_screen(s_parent, tr(STR_YK_SET_T), NULL);
        wt_chrome_head(s_scr);
        wt_body_para(s_scr, tr(STR_YK_SET_B), SY(120));
        wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, exit_cb, NULL);
        break;
    case YS_YOURS: {
        s_scr = wt_screen(s_parent, tr(STR_YK_YOURS_T), NULL);
        wt_chrome_head(s_scr);
        wt_body_para(s_scr, tr(STR_YK_YOURS_B), SY(120));
        // A new key is bound to the real signer's keys, which only the real
        // signer has open: no REPLACE in the decoy.
        if (!kiss_session_decoy())
            wt_arrow_action(s_scr, tr(STR_YK_REPLACE), false, false, WT_ACT_X,
                            WT_ACTION_Y, SX(200), false, replace_cb, NULL);
        if (kiss_duress_key_mode() != WDK_OFF) {
            lv_obj_t *off = wt_word_action(s_scr, LV_SYMBOL_CLOSE,
                                           tr(STR_YK_TURN_OFF), true, WT_INK,
                                           false, off_cb, NULL);
            lv_obj_set_pos(off, SX(300), WT_ACTION_Y + SY(6));
        }
        wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, exit_cb, NULL);
        break;
    }
    case YS_NOT_YOURS:
        s_scr = wt_screen(s_parent, tr(STR_YK_ROW), NULL);
        wt_chrome_head(s_scr);
        wt_body_para(s_scr, tr(STR_YK_NOT_YOURS_B), SY(120));
        wt_arrow_action(s_scr, tr(STR_YK_BACKUP_BTN), false, false, WT_ACT_X,
                        WT_ACTION_Y, SX(380), false, backup_cb, NULL);
        not_now();
        break;
    case YS_OFFING:
        // Turning it off is one write on the key's task; done when it is.
        s_scr = wt_screen(s_parent, tr(STR_YK_ROW), NULL);
        wt_chrome_head(s_scr);
        poll_start();
        break;
    default:
        s_scr = wt_screen(s_parent, tr(STR_YK_FAIL_T), NULL);
        wt_chrome_head(s_scr);
        wt_body_para(s_scr, tr(fail_text(s_fail)), SY(120));
        wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, false, WT_ACT_X,
                        WT_ACTION_Y, SX(260), false, again_cb, NULL);
        not_now();
        break;
    }
}

void kiss_yubikey_ui_open(lv_obj_t *parent, void (*done_cb)(void))
{
    s_parent = parent ? parent : lv_screen_active();
    s_done = done_cb;
    s_pending = -1;
    show(YS_PLUG);
}
