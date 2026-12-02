// The YubiKey's Authenticator applet. See kiss_yubikey.h.
#include "kiss_yubikey.h"

#include <string.h>

#include "kiss_wipe.h"

// YKOATH: the applet id, the instructions and the tags this file uses.
static const uint8_t OATH_AID[] = { 0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01 };
#define INS_PUT       0x01
#define INS_DELETE    0x02
#define INS_SELECT    0xA4
#define INS_CALCULATE 0xA2
#define TAG_NAME      0x71
#define TAG_KEY       0x73
#define TAG_CHALLENGE 0x74
#define TAG_FULL      0x75
#define KEY_TOTP_SHA256 0x22    // high nibble TOTP (0x20), low HMAC-SHA256 (0x02)
#define DIGITS        6

#define SW_AUTH_REQUIRED 0x6982
#define SW_NO_SUCH       0x6984
#define SW_NO_SPACE      0x6A84

// One short APDU: header, Lc, data, Le 0. Every command here is under 255
// bytes of data, so short form always fits.
static int apdu(kiss_sc_xfer_fn xfer, void *ctx, uint8_t ins, uint8_t p1,
                uint8_t p2, const uint8_t *data, size_t len,
                uint8_t *resp, size_t cap, size_t *rlen, uint16_t *sw)
{
    uint8_t cmd[5 + 255 + 1];
    if (len > 255)
        return YK_ERR_ARG;
    cmd[0] = 0x00;
    cmd[1] = ins;
    cmd[2] = p1;
    cmd[3] = p2;
    cmd[4] = (uint8_t)len;
    if (len) memcpy(cmd + 5, data, len);
    cmd[5 + len] = 0x00;
    *rlen = 0;
    *sw = 0;
    int rc = xfer(ctx, cmd, 6 + len, resp, cap, rlen, sw);
    kiss_wipe(cmd, sizeof cmd);
    if (rc != 0)
        return YK_ERR_IO;
    if (*rlen > cap)
        return YK_ERR_REPLY;
    return YK_OK;
}

static int name_len(const char *name)
{
    if (!name)
        return -1;
    size_t n = strnlen(name, YK_NAME_MAX + 1);
    return (n == 0 || n > YK_NAME_MAX) ? -1 : (int)n;
}

// Walk a select response's TLVs. Only the challenge tag (0x74) matters: it is
// present exactly when the Authenticator has a password.
static bool has_tag(const uint8_t *r, size_t n, uint8_t tag)
{
    size_t i = 0;
    while (i + 2 <= n) {
        uint8_t t = r[i], l = r[i + 1];
        if (i + 2 + l > n)
            return false;               // a short TLV: no claim either way
        if (t == tag)
            return true;
        i += 2 + (size_t)l;
    }
    return false;
}

int kiss_yk_select(kiss_sc_xfer_fn xfer, void *ctx)
{
    if (!xfer)
        return YK_ERR_ARG;
    uint8_t r[128];
    size_t n = 0;
    uint16_t sw = 0;
    int rc = apdu(xfer, ctx, INS_SELECT, 0x04, 0x00, OATH_AID, sizeof OATH_AID,
                  r, sizeof r, &n, &sw);
    if (rc != YK_OK)
        return rc;
    if (sw != SC_SW_OK)
        return YK_ERR_NOT_OATH;
    return has_tag(r, n, TAG_CHALLENGE) ? YK_ERR_PASSWORD : YK_OK;
}

static int status(uint16_t sw)
{
    switch (sw) {
    case SC_SW_OK:         return YK_OK;
    case SW_AUTH_REQUIRED: return YK_ERR_PASSWORD;
    case SW_NO_SUCH:       return YK_ERR_NO_ENTRY;
    case SW_NO_SPACE:      return YK_ERR_FULL;
    default:               return YK_ERR_REPLY;
    }
}

int kiss_yk_put(kiss_sc_xfer_fn xfer, void *ctx, const char *name,
                const uint8_t secret[YK_SECRET_LEN])
{
    int nl = name_len(name);
    if (!xfer || nl < 0 || !secret)
        return YK_ERR_ARG;
    uint8_t d[2 + YK_NAME_MAX + 4 + YK_SECRET_LEN];
    size_t k = 0;
    d[k++] = TAG_NAME;
    d[k++] = (uint8_t)nl;
    memcpy(d + k, name, (size_t)nl);
    k += (size_t)nl;
    d[k++] = TAG_KEY;
    d[k++] = 2 + YK_SECRET_LEN;
    d[k++] = KEY_TOTP_SHA256;
    d[k++] = DIGITS;
    memcpy(d + k, secret, YK_SECRET_LEN);
    k += YK_SECRET_LEN;
    // No property tag: no touch, which is the point. A YubiKey waiting for a
    // touch blinks, and a blinking YubiKey on the game screen is a tell.
    uint8_t r[16];
    size_t n = 0;
    uint16_t sw = 0;
    int rc = apdu(xfer, ctx, INS_PUT, 0, 0, d, k, r, sizeof r, &n, &sw);
    kiss_wipe(d, sizeof d);
    return rc != YK_OK ? rc : status(sw);
}

int kiss_yk_calculate(kiss_sc_xfer_fn xfer, void *ctx, const char *name,
                      const uint8_t chal[YK_CHAL_LEN],
                      uint8_t answer[YK_ANSWER_LEN])
{
    int nl = name_len(name);
    if (!xfer || nl < 0 || !chal || !answer)
        return YK_ERR_ARG;
    uint8_t d[2 + YK_NAME_MAX + 2 + YK_CHAL_LEN];
    size_t k = 0;
    d[k++] = TAG_NAME;
    d[k++] = (uint8_t)nl;
    memcpy(d + k, name, (size_t)nl);
    k += (size_t)nl;
    d[k++] = TAG_CHALLENGE;
    d[k++] = YK_CHAL_LEN;
    memcpy(d + k, chal, YK_CHAL_LEN);
    k += YK_CHAL_LEN;
    uint8_t r[64];
    size_t n = 0;
    uint16_t sw = 0;
    int rc = apdu(xfer, ctx, INS_CALCULATE, 0x00, 0x00 /* full response */,
                  d, k, r, sizeof r, &n, &sw);
    if (rc == YK_OK)
        rc = status(sw);
    // Exactly one TLV: tag 0x75, length 1 + 32, the digits byte, the HMAC.
    // Anything else, a truncated code included, is refused rather than read.
    if (rc == YK_OK &&
        !(n == 3 + YK_ANSWER_LEN && r[0] == TAG_FULL &&
          r[1] == 1 + YK_ANSWER_LEN && r[2] == DIGITS))
        rc = YK_ERR_REPLY;
    if (rc == YK_OK)
        memcpy(answer, r + 3, YK_ANSWER_LEN);
    kiss_wipe(r, sizeof r);
    return rc;
}

int kiss_yk_delete(kiss_sc_xfer_fn xfer, void *ctx, const char *name)
{
    int nl = name_len(name);
    if (!xfer || nl < 0)
        return YK_ERR_ARG;
    uint8_t d[2 + YK_NAME_MAX];
    d[0] = TAG_NAME;
    d[1] = (uint8_t)nl;
    memcpy(d + 2, name, (size_t)nl);
    uint8_t r[16];
    size_t n = 0;
    uint16_t sw = 0;
    int rc = apdu(xfer, ctx, INS_DELETE, 0, 0, d, 2 + (size_t)nl, r, sizeof r,
                  &n, &sw);
    return rc != YK_OK ? rc : status(sw);
}
