// Desktop tests for main/kiss_yubikey.c, against an emulated Authenticator
// applet that follows the YKOATH description: select, put, calculate, delete.
//
// What matters most is the answer: the 32 bytes kiss_yk_calculate returns
// must be HMAC-SHA256(secret, challenge) and nothing else, and any reply that
// is not exactly the full response must be refused rather than read.
#include <stdio.h>
#include <string.h>

#include <wally_crypto.h>

#include "kiss_yubikey.h"

static int yfails;

static void ychk(const char *name, int ok)
{
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); yfails++; }
}

// ---- the emulated applet ----
#define EMU_MAX 4
static struct {
    char name[65];
    uint8_t type;
    uint8_t digits;
    uint8_t key[64];
    size_t key_len;
    bool touch;
    bool used;
} emu_e[EMU_MAX];
static bool emu_selected, emu_password, emu_not_oath, emu_io_fail;
static int emu_mangle;          // 1 truncated reply, 2 wrong digits, 3 short HMAC
static uint8_t emu_last_ins;

static void emu_reset(void)
{
    memset(emu_e, 0, sizeof emu_e);
    emu_selected = emu_password = emu_not_oath = emu_io_fail = false;
    emu_mangle = 0;
}

static int emu_find(const uint8_t *n, size_t nl)
{
    for (int i = 0; i < EMU_MAX; i++)
        if (emu_e[i].used && strlen(emu_e[i].name) == nl &&
            memcmp(emu_e[i].name, n, nl) == 0)
            return i;
    return -1;
}

// Parse one TLV at d[*i]; 0 on success.
static int tlv(const uint8_t *d, size_t len, size_t *i, uint8_t *tag,
               const uint8_t **val, size_t *vl)
{
    if (*i + 2 > len) return -1;
    *tag = d[*i];
    *vl = d[*i + 1];
    if (*i + 2 + *vl > len) return -1;
    *val = d + *i + 2;
    *i += 2 + *vl;
    return 0;
}

static int emu_xfer(void *ctx, const uint8_t *cmd, size_t cmd_len,
                    uint8_t *resp, size_t resp_cap, size_t *resp_len,
                    uint16_t *sw)
{
    (void)ctx;
    *resp_len = 0;
    if (emu_io_fail) return -1;
    if (cmd_len < 5) { *sw = 0x6700; return 0; }
    const uint8_t ins = cmd[1];
    const size_t lc = cmd[4];
    if (5 + lc > cmd_len) { *sw = 0x6700; return 0; }
    const uint8_t *d = cmd + 5;
    emu_last_ins = ins;

    if (ins == 0xA4) {
        static const uint8_t aid[] = { 0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01 };
        if (emu_not_oath || lc != sizeof aid || memcmp(d, aid, sizeof aid)) {
            *sw = 0x6A82;
            return 0;
        }
        emu_selected = true;
        // version 0x79, name 0x71 (the device's id), challenge 0x74 if a
        // password is set, algorithm 0x7b
        uint8_t r[] = { 0x79, 3, 5, 4, 3, 0x71, 8, 1, 2, 3, 4, 5, 6, 7, 8,
                        0x74, 8, 9, 9, 9, 9, 9, 9, 9, 9, 0x7b, 1, 1 };
        size_t n = sizeof r;
        if (!emu_password) {           // drop the 0x74 TLV and keep the rest
            memmove(r + 15, r + 25, 3);
            n -= 10;
        }
        if (n > resp_cap) return -1;
        memcpy(resp, r, n);
        *resp_len = n;
        *sw = 0x9000;
        return 0;
    }
    if (!emu_selected) { *sw = 0x6D00; return 0; }
    if (emu_password) { *sw = 0x6982; return 0; }

    size_t i = 0;
    uint8_t tag;
    const uint8_t *v;
    size_t vl;
    if (tlv(d, lc, &i, &tag, &v, &vl) || tag != 0x71 || vl == 0 || vl > 64) {
        *sw = 0x6A80;
        return 0;
    }
    const uint8_t *nm = v;
    const size_t nl = vl;

    if (ins == 0x01) {                  // PUT
        if (tlv(d, lc, &i, &tag, &v, &vl) || tag != 0x73 || vl < 3) {
            *sw = 0x6A80;
            return 0;
        }
        int at = emu_find(nm, nl);
        for (int k = 0; at < 0 && k < EMU_MAX; k++)
            if (!emu_e[k].used) at = k;
        if (at < 0) { *sw = 0x6A84; return 0; }
        memset(&emu_e[at], 0, sizeof emu_e[at]);
        memcpy(emu_e[at].name, nm, nl);
        emu_e[at].type = v[0];
        emu_e[at].digits = v[1];
        emu_e[at].key_len = vl - 2;
        memcpy(emu_e[at].key, v + 2, vl - 2);
        while (i < lc) {                // optional property tag
            if (tlv(d, lc, &i, &tag, &v, &vl)) { *sw = 0x6A80; return 0; }
            if (tag == 0x78 && vl >= 1 && (v[0] & 0x02)) emu_e[at].touch = true;
        }
        emu_e[at].used = true;
        *sw = 0x9000;
        return 0;
    }
    if (ins == 0x02) {                  // DELETE
        int at = emu_find(nm, nl);
        if (at < 0) { *sw = 0x6984; return 0; }
        emu_e[at].used = false;
        *sw = 0x9000;
        return 0;
    }
    if (ins == 0xA2) {                  // CALCULATE
        if (tlv(d, lc, &i, &tag, &v, &vl) || tag != 0x74) {
            *sw = 0x6A80;
            return 0;
        }
        int at = emu_find(nm, nl);
        if (at < 0) { *sw = 0x6984; return 0; }
        uint8_t mac[32];
        wally_hmac_sha256(emu_e[at].key, emu_e[at].key_len, v, vl, mac, 32);
        const bool trunc = cmd[3] == 0x01 || emu_mangle == 1;
        if (trunc) {
            uint8_t r[] = { 0x76, 5, emu_e[at].digits, mac[0], mac[1], mac[2], mac[3] };
            memcpy(resp, r, sizeof r);
            *resp_len = sizeof r;
        } else {
            size_t ml = emu_mangle == 3 ? 20 : 32;
            resp[0] = 0x75;
            resp[1] = (uint8_t)(1 + ml);
            resp[2] = emu_mangle == 2 ? 8 : emu_e[at].digits;
            memcpy(resp + 3, mac, ml);
            *resp_len = 3 + ml;
        }
        *sw = 0x9000;
        return 0;
    }
    *sw = 0x6D00;
    return 0;
}

int test_yubikey(void)
{
    yfails = 0;
    uint8_t secret[YK_SECRET_LEN], chal[YK_CHAL_LEN] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t ans[YK_ANSWER_LEN], want[32];
    for (int i = 0; i < YK_SECRET_LEN; i++) secret[i] = (uint8_t)(0x40 + i);
    wally_hmac_sha256(secret, sizeof secret, chal, sizeof chal, want, 32);

    emu_reset();
    ychk("yk: select finds the Authenticator", kiss_yk_select(emu_xfer, NULL) == YK_OK);
    ychk("yk: put stores the entry", kiss_yk_put(emu_xfer, NULL, "Email", secret) == YK_OK);
    ychk("yk: put asks for TOTP + HMAC-SHA256, 6 digits",
         emu_e[0].used && emu_e[0].type == 0x22 && emu_e[0].digits == 6 &&
         emu_e[0].key_len == 32 && memcmp(emu_e[0].key, secret, 32) == 0);
    ychk("yk: put asks for no touch", emu_e[0].used && !emu_e[0].touch);
    memset(ans, 0, sizeof ans);
    ychk("yk: calculate answers", kiss_yk_calculate(emu_xfer, NULL, "Email", chal, ans) == YK_OK);
    ychk("yk: the answer is HMAC-SHA256(secret, challenge)", memcmp(ans, want, 32) == 0);

    uint8_t chal2[YK_CHAL_LEN] = { 8, 7, 6, 5, 4, 3, 2, 1 };
    ychk("yk: another challenge gives another answer",
         kiss_yk_calculate(emu_xfer, NULL, "Email", chal2, ans) == YK_OK &&
         memcmp(ans, want, 32) != 0);

    ychk("yk: put of the same name replaces it",
         kiss_yk_put(emu_xfer, NULL, "Email", secret) == YK_OK &&
         !emu_e[1].used);

    ychk("yk: calculate on a name not there is refused",
         kiss_yk_calculate(emu_xfer, NULL, "Bank", chal, ans) == YK_ERR_NO_ENTRY);

    emu_mangle = 1;
    memset(ans, 0xAA, sizeof ans);
    ychk("yk: a truncated reply is refused",
         kiss_yk_calculate(emu_xfer, NULL, "Email", chal, ans) == YK_ERR_REPLY);
    ychk("yk: a refused reply leaves the answer untouched", ans[0] == 0xAA && ans[31] == 0xAA);
    emu_mangle = 2;
    ychk("yk: a reply with other digits is refused",
         kiss_yk_calculate(emu_xfer, NULL, "Email", chal, ans) == YK_ERR_REPLY);
    emu_mangle = 3;
    ychk("yk: a short HMAC is refused",
         kiss_yk_calculate(emu_xfer, NULL, "Email", chal, ans) == YK_ERR_REPLY);
    emu_mangle = 0;

    ychk("yk: delete removes the entry", kiss_yk_delete(emu_xfer, NULL, "Email") == YK_OK);
    ychk("yk: then calculate finds nothing",
         kiss_yk_calculate(emu_xfer, NULL, "Email", chal, ans) == YK_ERR_NO_ENTRY);
    ychk("yk: delete of a missing entry says so",
         kiss_yk_delete(emu_xfer, NULL, "Email") == YK_ERR_NO_ENTRY);

    ychk("yk: an empty name is refused", kiss_yk_put(emu_xfer, NULL, "", secret) == YK_ERR_ARG);
    ychk("yk: a name over 32 characters is refused",
         kiss_yk_put(emu_xfer, NULL, "abcdefghijklmnopqrstuvwxyz0123456", secret) == YK_ERR_ARG);

    emu_reset();
    emu_password = true;
    ychk("yk: an Authenticator password is reported",
         kiss_yk_select(emu_xfer, NULL) == YK_ERR_PASSWORD);

    emu_reset();
    emu_not_oath = true;
    ychk("yk: a card without the applet is not a YubiKey",
         kiss_yk_select(emu_xfer, NULL) == YK_ERR_NOT_OATH);

    emu_reset();
    emu_io_fail = true;
    ychk("yk: an unplugged YubiKey is an IO error",
         kiss_yk_select(emu_xfer, NULL) == YK_ERR_IO);

    printf("yubikey: %d failures\n", yfails);
    return yfails;
}
