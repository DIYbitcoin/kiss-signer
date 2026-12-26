// What the camera decoder makes of a picture, and of one QR symbol's cells.
//
// Input: [bit 0 clear][width][height][pixels], or [bit 0 set][size][cells]
#include "fuzz.h"
#include "k_quirc_internal.h"

static void symbol(const uint8_t *p, size_t n)
{
    struct quirc_code *code = calloc(1, sizeof *code);
    struct quirc_data *out = malloc(sizeof *out);
    struct datastream *ds = malloc(sizeof *ds);
    code->size = p[0];
    if (--n > sizeof code->cell_bitmap) n = sizeof code->cell_bitmap;
    memcpy(code->cell_bitmap, p + 1, n);
    if (!quirc_decode_internal(code, out, ds))
        MUST(out->payload_len >= 0 && out->payload_len < K_QUIRC_MAX_PAYLOAD, "payload length");
    free(code); free(out); free(ds);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 4) return 0;
    if (data[0] & 1) { symbol(data + 1, size - 1); return 0; }
    int w = data[1] % 141 + 1, h = data[2] % 141 + 1;
    size_t have = size - 3, all = (size_t)w * (size_t)h;
    uint8_t *img = malloc(all);
    memset(img, 255, all);
    memcpy(img, data + 3, have < all ? have : all);
    k_quirc_result_t *res = malloc(2 * sizeof *res);
    int found = k_quirc_decode_grayscale(img, w, h, res, 2, data[0] >> 1 & 1);
    MUST(found >= 0 && found <= 2, "symbol count");
    free(res); free(img);
    return 0;
}
