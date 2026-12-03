// SD card platform seam — see platform_sd.h. PSBTs use the simple operations;
// the sealed seed uses atomic replace/delete so a pulled card cannot truncate
// the only durable destination during a storage-mode migration.
#include "platform_sd.h"
#include "sha256/sha256.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kiss_simpath.h"

#ifndef ESP_PLATFORM

// Overridable, like SIMSD in sim_main.c and for the same reason: two host
// builds running at once otherwise share one fake card, and a walk reading
// another run's files fails in ways that belong to neither.
//
// At RUN time now, not only at compile time. A -DSD_BASE only separates two
// builds, and the collision that was actually happening is two runs of the SAME
// build -- gates and hand runs, in one checkout, by different people. See
// kiss_simpath.h; KISS_SIM_TMP unset leaves this exactly "/tmp/simsd".
#ifndef SD_BASE
KISS_SIM_PATH_FN(sd_base_path, "simsd")
#define SD_BASE sd_base_path()
#endif
static int s_test_present = 1;
static unsigned s_test_fail;
static int s_test_fail_skip;

void platform_sd_test_set_present(int present) { s_test_present = present != 0; }
void platform_sd_test_fail_next(unsigned flags) { s_test_fail = flags; }
void platform_sd_test_fail_skip(int n) { s_test_fail_skip = n; }
static int s_test_writes;
int platform_sd_test_writes(void) { return s_test_writes; }

static int test_fail(unsigned flag)
{
    if (!(s_test_fail & flag)) return 0;
    if (s_test_fail_skip > 0) { s_test_fail_skip--; return 0; }
    s_test_fail &= ~flag;
    return 1;
}

int platform_sd_mount(void)
{
    if (!s_test_present) return -2;
    if (mkdir(SD_BASE, 0777) != 0 && errno != EEXIST) return -1;
    struct stat st;
    return stat(SD_BASE, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
}
void platform_sd_unmount(void) {}
int platform_sd_probe(void) { return platform_sd_mount() == 0 ? 1 : 0; }

int platform_sd_info(platform_sd_info_t *out)
{
    if (platform_sd_mount() != 0) return -2;
    // A fixed 32 GB class card (what the real cards on the bench report), with
    // the fake card's own bytes as the used side, so the number moves when a
    // test writes a file and every walk of the same fixtures reads the same
    // figures. statvfs would answer for the host disk, which is nobody's card.
    out->total_bytes = 31914983424ull;
    uint64_t used = 0;
    DIR *d = opendir(SD_BASE);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char p[SD_PATH_MAX];
        if (snprintf(p, sizeof p, "%s/%s", SD_BASE, e->d_name) >= (int)sizeof p)
            continue;
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode))
            used += (uint64_t)st.st_size;
    }
    closedir(d);
    out->free_bytes = used < out->total_bytes ? out->total_bytes - used : 0;
    snprintf(out->name, sizeof out->name, "SIMSD");
    return 0;
}

#else

#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "esp_log.h"
#define SD_BASE "/sdcard"
static const char *TAG = "sd";

static sdmmc_card_t *s_card;
static sd_pwr_ctrl_handle_t s_pwr;   // LDO stays claimed across mounts

int platform_sd_mount(void)
{
    if (s_card) {
        if (sdmmc_get_status(s_card) == ESP_OK)
            return 0;
        // A card can be pulled between the home-screen probe and a secret
        // operation. Drop that stale VFS/card object here too, so RETRY after
        // reinsertion performs a real mount instead of trusting s_card.
        esp_vfs_fat_sdcard_unmount(SD_BASE, s_card);
        s_card = NULL;
    }
    if (!s_pwr) {
        sd_pwr_ctrl_ldo_config_t lc = { .ldo_chan_id = 4 };   // card VDD on this board
        if (sd_pwr_ctrl_new_on_chip_ldo(&lc, &s_pwr) != ESP_OK)
            return -1;
    }
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = s_pwr;
    const sdmmc_slot_config_t slot = {   // slot 0 pins come from IO MUX
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 4,
        .flags = 0,
    };
    const esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };
    esp_err_t rc = esp_vfs_fat_sdmmc_mount(SD_BASE, &host, &slot, &mc, &s_card);
    if (rc != ESP_OK) {
        // The one line that says, at the bench, whether the card or the wiring
        // is the problem; the home badge cannot be read on a board whose
        // layout has not landed yet.
        ESP_LOGW(TAG, "SD: mount failed (%s)", esp_err_to_name(rc));
        s_card = NULL;
        return -2;
    }
    ESP_LOGI(TAG, "SD: mounted");
    return 0;
}

void platform_sd_unmount(void)
{
    if (s_card) {
        esp_vfs_fat_sdcard_unmount(SD_BASE, s_card);
        s_card = NULL;
    }
}

int platform_sd_probe(void)
{
    // mount() validates an existing mount and remounts after a pull/reinsert.
    return platform_sd_mount() == 0 ? 1 : 0;
}

int platform_sd_info(platform_sd_info_t *out)
{
    if (platform_sd_mount() != 0 || !s_card) return -2;
    // esp_vfs_fat_info walks the FAT for the free cluster count on the first
    // call after mount; FAT32's FSINFO sector usually answers after that. If a
    // large card ever makes this a visible stall on open, that is a screen
    // problem to solve there, not a reason to guess here.
    if (esp_vfs_fat_info(SD_BASE, &out->total_bytes, &out->free_bytes) != ESP_OK)
        return -1;
    // CID product name: 5 characters, not NUL terminated in the register.
    size_t n = sizeof out->name - 1 < sizeof s_card->cid.name
                   ? sizeof out->name - 1 : sizeof s_card->cid.name;
    memcpy(out->name, s_card->cid.name, n);
    out->name[n] = 0;
    return 0;
}

#endif

static int name_ok(const char *name)
{
    if (!name || !name[0] || strlen(name) >= SD_NAME_LEN) return 0;
    if (name[0] == '.' || strstr(name, "..")) return 0;
    return strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

static int name_is_signed(const char *name)
{
    size_t n = strlen(name);
    return n >= 12 && strcasecmp(name + n - 12, "-signed.psbt") == 0;
}

static int name_cmp(const void *a, const void *b)
{
    const char *na = a, *nb = b;
    int sa = name_is_signed(na), sb = name_is_signed(nb);
    if (sa != sb) return sa - sb;       // work still to sign first; signed files below
    return strcasecmp(na, nb);          // stable, obvious A-Z order within each group
}

// Preserve short names. Long names include a digest of the complete source,
// so truncating their readable prefix cannot merge distinct transactions.
int platform_sd_signed_name(const char *src, char *out, size_t cap)
{
    if (!name_ok(src) || !out) return -3;
    size_t n = strlen(src);
    if (n <= 5 || strcasecmp(src + n - 5, ".psbt") != 0) return -3;
    char result[SD_NAME_LEN];
    if (name_is_signed(src)) {
        memcpy(result, src, n + 1);
    } else if (n - 5 <= SD_NAME_LEN - 1 - 12) {
        snprintf(result, sizeof result, "%.*s-signed.psbt", (int)(n - 5), src);
    } else {
        // ASCII case folding matches FAT names and the signed-sibling scan.
        uint8_t folded[SD_NAME_LEN], digest[32];
        for (size_t i = 0; i < n; i++)
            folded[i] = src[i] >= 'A' && src[i] <= 'Z' ? src[i] + ('a' - 'A') : (uint8_t)src[i];
        CRYAL_SHA256_CTX ctx;
        ur_bundled_sha256_init(&ctx);
        ur_bundled_sha256_update(&ctx, folded, n);
        ur_bundled_sha256_final(&ctx, digest);
        char hex[17];
        for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        size_t prefix = SD_NAME_LEN - 1 - 12 - 1 - 16;
        // Do not cut through a UTF-8 character in the readable prefix.
        while (prefix && ((uint8_t)src[prefix] & 0xc0) == 0x80) prefix--;
        snprintf(result, sizeof result, "%.*s-%s-signed.psbt", (int)prefix, src, hex);
    }
    if (strlen(result) >= cap) return -3;
    memcpy(out, result, strlen(result) + 1);  // src and out may alias
    return 0;
}

static int is_sibling_of(const char *signed_name, const char *src)
{
    char expected[SD_NAME_LEN];
    return !name_is_signed(src) &&
           platform_sd_signed_name(src, expected, sizeof expected) == 0 &&
           strcasecmp(expected, signed_name) == 0;
}

// One pass over the directory. See platform_sd.h for why it must be the
// directory and not the caller's array.
static int signed_pass(char names[][SD_NAME_LEN], uint8_t *mark, int n,
                       char *victim, size_t victim_len)
{
    DIR *d = opendir(SD_BASE);
    if (!d)
        return -1;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        if (nm[0] == '.' || strlen(nm) >= SD_NAME_LEN || !name_is_signed(nm))
            continue;
        size_t base = strlen(nm) - 12;      // strlen("-signed.psbt")
        found++;
        if (victim) {                       // caller wants one to delete
            snprintf(victim, victim_len, "%s", nm);
            break;                          // close the dir BEFORE unlinking
        }
        if (!mark || base == 0)             // a bare "-signed.psbt" owns nothing
            continue;
        for (int i = 0; i < n; i++)
            if (is_sibling_of(nm, names[i]))
                mark[i] = 1;
    }
    closedir(d);
    return found;
}

int platform_sd_list_signed(char names[][SD_NAME_LEN], int max, int *total)
{
    DIR *d = opendir(SD_BASE);
    if (!d)
        return -1;
    int n = 0, all = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        if (nm[0] == '.' || strlen(nm) >= SD_NAME_LEN || !name_is_signed(nm))
            continue;
        all++;
        int at = 0;
        while (at < n && strcasecmp(names[at], nm) <= 0)
            at++;
        if (at >= max)
            continue;
        for (int i = (n < max ? n : max - 1); i > at; i--)
            memcpy(names[i], names[i - 1], SD_NAME_LEN);
        snprintf(names[at], SD_NAME_LEN, "%s", nm);
        if (n < max)
            n++;
    }
    closedir(d);
    if (total)
        *total = all;
    return n;
}

int platform_sd_signed_scan(char names[][SD_NAME_LEN], uint8_t *mark,
                            int n, int del)
{
    if (mark)
        memset(mark, 0, (size_t)(n > 0 ? n : 0));
    if (!del)
        return signed_pass(names, mark, n, NULL, 0);

    // Deleting: take ONE victim per pass and close the directory before
    // unlinking it. FATFS makes no promise about f_readdir after f_unlink in the
    // same directory, and a delete-in-place loop can silently skip files --
    // which would leave the REMOVE control up after a hold that looked like it
    // worked. Cards hold tens of files and this runs once per hold, so the
    // extra opendir per file costs nothing anyone can feel.
    int removed = 0;
    for (;;) {
        char victim[SD_NAME_LEN];
        victim[0] = 0;
        int rc = signed_pass(NULL, NULL, 0, victim, sizeof victim);
        if (rc < 0)
            return removed ? removed : -1;
        if (!victim[0])
            return removed;                 // nothing left to take
        if (platform_sd_delete(victim) != 0)
            return removed;                 // stop on the first refusal; the
        removed++;                          // control stays up with what survived
    }
}

int platform_sd_list_psbt(char names[][SD_NAME_LEN], int max, int *total)
{
    DIR *d = opendir(SD_BASE);
    if (!d)
        return -1;
    int n = 0, all = 0;
    struct dirent *e;
    // Read the WHOLE directory and keep the `max` names that sort first. The
    // old loop stopped reading at max, which capped the list in FAT directory
    // order -- effectively creation order -- so which files a full card showed
    // had nothing to do with the order on screen, and the files that vanished
    // gave no sign they existed. On a real device test that read as "the card
    // has two files" when it had nine. Insertion keeps memory bounded at the
    // caller's array, and max is small, so N*max is nothing.
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t l = strlen(nm);
        if (nm[0] == '.')                     // macOS AppleDouble junk on real cards
            continue;
        if (l < 6 || l >= SD_NAME_LEN || strcasecmp(nm + l - 5, ".psbt") != 0)
            continue;
        all++;
        int at = 0;
        while (at < n && name_cmp(names[at], nm) <= 0)
            at++;
        if (at >= max)                        // sorts past the window: not kept,
            continue;                         // but still counted in `all`
        for (int i = (n < max ? n : max - 1); i > at; i--)
            memcpy(names[i], names[i - 1], SD_NAME_LEN);
        snprintf(names[at], SD_NAME_LEN, "%s", nm);
        if (n < max)
            n++;
    }
    closedir(d);
    if (total)
        *total = all;
    return n;
}

int platform_sd_list_firmware(char names[][SD_NAME_LEN], int max, int *total)
{
    DIR *d = opendir(SD_BASE);
    if (!d)
        return -1;
    int n = 0, all = 0;
    struct dirent *e;
    // Same insertion sort over the WHOLE directory as list_psbt, for the same
    // reason: stopping at max would cap the list in FAT creation order, so which
    // image a full card offered would have nothing to do with the one on screen.
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t l = strlen(nm);
        if (nm[0] == '.')
            continue;
        if (l < 5 || l >= SD_NAME_LEN || strcasecmp(nm + l - 4, ".bin") != 0)
            continue;
        all++;
        int at = 0;
        while (at < n && strcasecmp(names[at], nm) <= 0)
            at++;
        if (at >= max)
            continue;
        for (int i = (n < max ? n : max - 1); i > at; i--)
            memcpy(names[i], names[i - 1], SD_NAME_LEN);
        snprintf(names[at], SD_NAME_LEN, "%s", nm);
        if (n < max)
            n++;
    }
    closedir(d);
    if (total)
        *total = all;
    return n;
}

int platform_sd_list_kef(char names[][SD_NAME_LEN], int max, int *total)
{
    DIR *d = opendir(SD_BASE);
    if (!d)
        return -1;
    int n = 0, all = 0;
    struct dirent *e;
    // Same insertion sort over the whole directory as the listers above, so a
    // full card offers its backups A-Z and not in FAT creation order.
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t l = strlen(nm);
        if (nm[0] == '.')
            continue;
        if (l < 5 || l >= SD_NAME_LEN || strcasecmp(nm + l - 4, ".kef") != 0)
            continue;
        all++;
        int at = 0;
        while (at < n && strcasecmp(names[at], nm) <= 0)
            at++;
        if (at >= max)
            continue;
        for (int i = (n < max ? n : max - 1); i > at; i--)
            memcpy(names[i], names[i - 1], SD_NAME_LEN);
        snprintf(names[at], SD_NAME_LEN, "%s", nm);
        if (n < max)
            n++;
    }
    closedir(d);
    if (total)
        *total = all;
    return n;
}

// 0, or -1 when the composed path would not fit. A truncated path is the worst
// possible answer: it names a file that is not there, so every caller reports a
// missing or unreadable card for a card that is fine.
static int full_path(char *dst, size_t dstsz, const char *name)
{
    int n = snprintf(dst, dstsz, "%s/%s", SD_BASE, name);
    if (n < 0 || (size_t)n >= dstsz) { dst[0] = 0; return -1; }
    return 0;
}

// The handle is just a FILE* and a sticky error flag. The flag exists because
// a caller loops on read_chunk and a card pulled mid loop must not look like a
// clean end of file: without it, ferror after a yank returns a short read, then
// zero, and a truncated image reads as a complete one.
struct platform_sd_file {
    FILE *f;
    int   failed;
};

platform_sd_file *platform_sd_open(const char *name, size_t *len)
{
    if (!name_ok(name))
        return NULL;
    char p[SD_PATH_MAX];
    if (full_path(p, sizeof p, name) != 0) return NULL;
    FILE *f = fopen(p, "rb");
    if (!f)
        return NULL;
    if (len) {
        *len = 0;
        // Size up front, so an image too big for the slot is refused before the
        // erase rather than halfway through it.
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
        long end = ftell(f);
        if (end < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
        *len = (size_t)end;
    }
    platform_sd_file *h = calloc(1, sizeof *h);
    if (!h) { fclose(f); return NULL; }
    h->f = f;
    return h;
}

int platform_sd_read_chunk(platform_sd_file *h, uint8_t *buf, size_t max, size_t *got)
{
    if (!h || !h->f || !buf || !got || max == 0) return -3;
    *got = 0;
    if (h->failed) return -3;
#ifndef ESP_PLATFORM
    if (test_fail(PLATFORM_SD_TEST_FAIL_READ)) { h->failed = 1; return -3; }
#endif
    size_t n = fread(buf, 1, max, h->f);
    if (ferror(h->f)) { h->failed = 1; return -3; }
    *got = n;
    return 0;
}

void platform_sd_close(platform_sd_file *h)
{
    if (!h) return;
    if (h->f) fclose(h->f);
    free(h);
}

// Same refusal as full_path, and for the same reason: a truncated .tmp path is
// a write that lands somewhere else and a rollback that cannot find what it
// wrote.
static int side_path(char *dst, size_t dstsz, const char *name, const char *suffix)
{
    int n = snprintf(dst, dstsz, "%s/%s%s", SD_BASE, name, suffix);
    if (n < 0 || (size_t)n >= dstsz) { dst[0] = 0; return -1; }
    return 0;
}

// Finish or roll back an interrupted atomic replace. A target that exists is
// authoritative. If it does not, .tmp can only coexist with .bak after the
// fully-written temp was verified and the old target was moved aside, so the
// temp is the committed candidate. A lone .bak is the previous good file.
static int recover_atomic(const char *name)
{
    char target[SD_PATH_MAX], tmp[SD_PATH_MAX], bak[SD_PATH_MAX];
    if (full_path(target, sizeof target, name) != 0 ||
        side_path(tmp, sizeof tmp, name, ".tmp") != 0 ||
        side_path(bak, sizeof bak, name, ".bak") != 0)
        return -3;
    // Every probe either finds the file or finds it absent: any other error
    // stops here, before anything moves or goes. Taken for absent, a .bak
    // that could not be probed would leave a verified .tmp looking like a
    // partial first write, and delete it.
    errno = 0;
    const int have_target = access(target, F_OK) == 0;
    if (!have_target && errno != ENOENT) return -2;
    if (have_target) {
        int rc = 0;
        if (remove(tmp) != 0 && errno != ENOENT) rc = PLATFORM_SD_ATOMIC_CLEANUP;
        if (remove(bak) != 0 && errno != ENOENT) rc = PLATFORM_SD_ATOMIC_CLEANUP;
        return rc;
    }
    errno = 0;
    int have_tmp = access(tmp, F_OK) == 0;
    if (!have_tmp && errno != ENOENT) return -2;
    errno = 0;
    int have_bak = access(bak, F_OK) == 0;
#ifndef ESP_PLATFORM
    if (test_fail(PLATFORM_SD_TEST_FAIL_PROBE)) { have_bak = 0; errno = EIO; }
#endif
    if (!have_bak && errno != ENOENT) return -2;
    if (have_tmp && have_bak) {
        // Promote the new file, and keep the previous one beside it: the new
        // one is not opened here, and the caller's read of it decides. The
        // next recovery with the target present removes it, as after any
        // finished write.
        return rename(tmp, target) == 0 ? 0 : -2;
    }
    if (have_bak) return rename(bak, target) == 0 ? 0 : -2;
    // A lone temp may be a power-cut partial first write; never promote it.
    if (have_tmp && remove(tmp) != 0 && errno != ENOENT)
        return PLATFORM_SD_ATOMIC_CLEANUP;
    return 0;
}

static int read_file(const char *name, uint8_t *buf, size_t max, size_t *len,
                     int recover)
{
    if (!name_ok(name) || !buf || !len || max == 0) return -3;
#ifndef ESP_PLATFORM
    if (test_fail(PLATFORM_SD_TEST_FAIL_READ)) return -3;
#endif
    // A recovery that could not put a file back cannot say the file is
    // missing: read errors only.
    if (recover && recover_atomic(name) < 0) return -3;
    char p[SD_PATH_MAX];
    if (full_path(p, sizeof p, name) != 0) return -3;
    errno = 0;
    FILE *f = fopen(p, "rb");
    if (!f)
        return errno == ENOENT ? -1 : -3;   // only absent is "missing"
    *len = fread(buf, 1, max, f);
    int io = ferror(f);
    // The byte past the buffer proves "too big". feof is not enough: a file
    // of exactly max bytes reads full without ever setting it, so it used to
    // be rejected even though it is the device's own PSBT ceiling.
    // Probe only after a complete, error-free read. After fread reports an I/O
    // error the stream position may be indeterminate, so another read is not a
    // valid size check; a short clean read already proves the file ended.
    int full = 0;
    if (!io && *len == max) {
        full = fgetc(f) != EOF;
        io |= ferror(f);  // the probe itself can fail, not just hit EOF
    }
    if (fclose(f) != 0) io = 1;
    return io ? -3 : (*len == 0 || full) ? -2 : 0;
}

int platform_sd_read(const char *name, uint8_t *buf, size_t max, size_t *len)
{
    return read_file(name, buf, max, len, 1);
}

int platform_sd_read_as_is(const char *name, uint8_t *buf, size_t max,
                           size_t *len)
{
    return read_file(name, buf, max, len, 0);
}

int platform_sd_write(const char *name, const uint8_t *buf, size_t len)
{
    if (!name_ok(name) || (!buf && len)) return -3;
    char p[SD_PATH_MAX];
    if (full_path(p, sizeof p, name) != 0) return -3;
    FILE *f = fopen(p, "wb");
    if (!f)
        return -1;
    size_t wr = fwrite(buf, 1, len, f);
    int rc = (fclose(f) == 0 && wr == len) ? 0 : -2;
    return rc;
}

static int file_matches(const char *path, const uint8_t *buf, size_t len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t chunk[128];
    size_t off = 0;
    int ok = 1;
    while (off < len) {
        size_t want = len - off < sizeof chunk ? len - off : sizeof chunk;
        size_t n = fread(chunk, 1, want, f);
        if (n != want || memcmp(chunk, buf + off, want) != 0) {
            ok = 0;
            break;
        }
        off += want;
    }
    if (ok && fgetc(f) != EOF) ok = 0;
    if (ferror(f)) ok = 0;
    // Do not combine these with ||: if ferror is true, short-circuiting would
    // skip fclose and leak one stream every time verification hits an I/O fault.
    if (fclose(f) != 0) ok = 0;
    memset(chunk, 0, sizeof chunk);
    return ok;
}

// Empty the temp file when it will not delete.
//
// THE SIGN SCREEN PRINTS A PROMISE ABOUT THIS FUNCTION. "No signature left this
// signer" is what an owner reads when a card write fails, and every negative
// return below is meant to make it true. The removes that back it out were
// `(void)remove(tmp)` -- attempted, never checked -- and two of them run after
// the temp has already been written, read back and byte-compared. A remove that
// loses there leaves a VERIFIED signature on the card under a .tmp name, and
// the screen says none is there.
//
// A remove can lose without the write having lost: the rename is the operation
// that fails on a directory the card will no longer update, and the remove is
// the same kind of operation.
//
// So: try the remove, and if the name survives, truncate it to nothing and try
// again. A zero-byte sidecar is not a signature by any reading, which is the
// property the promise needs. recover_atomic sweeps the name itself on the next
// write to it, so this does not have to succeed at deleting -- only at emptying.
static void scrub_tmp(const char *tmp)
{
    if (remove(tmp) == 0 || errno == ENOENT) return;
    FILE *f = fopen(tmp, "wb");
    if (f) fclose(f);
    (void)remove(tmp);
}

static int write_atomic(const char *name, const uint8_t *buf, size_t len,
                        int keep_bak)
{
    if (!name_ok(name) || !buf || len == 0) return -3;
#ifndef ESP_PLATFORM
    s_test_writes++;
    if (test_fail(PLATFORM_SD_TEST_FAIL_WRITE)) return -2;
#endif
    if (recover_atomic(name) < 0) return -2;

    char target[SD_PATH_MAX], tmp[SD_PATH_MAX], bak[SD_PATH_MAX];
    if (full_path(target, sizeof target, name) != 0 ||
        side_path(tmp, sizeof tmp, name, ".tmp") != 0 ||
        side_path(bak, sizeof bak, name, ".bak") != 0)
        return -3;
    (void)remove(tmp);

    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    size_t wr = fwrite(buf, 1, len, f);
    int rc = wr == len && fflush(f) == 0 ? 0 : -2;
    if (rc == 0 && fsync(fileno(f)) != 0) rc = -2;
    if (fclose(f) != 0) rc = -2;
    if (rc != 0 || !file_matches(tmp, buf, len)) {
        scrub_tmp(tmp);
        return -2;
    }

#ifndef ESP_PLATFORM
    if (test_fail(PLATFORM_SD_TEST_FAIL_RENAME)) {
        scrub_tmp(tmp);
        return -2;
    }
#endif
    (void)remove(bak);
    int had_target = access(target, F_OK) == 0;
    if (had_target && rename(target, bak) != 0) {
        scrub_tmp(tmp);
        return -2;
    }
#ifndef ESP_PLATFORM
    // The promotion failed, the previous file could not be put back, and
    // the new one could not be removed.
    if (test_fail(PLATFORM_SD_TEST_FAIL_PROMOTE))
        return PLATFORM_SD_ATOMIC_UNSURE;
#endif
    if (rename(tmp, target) != 0) {
        // The previous file could not be put back: a card that cannot be
        // reached cannot show the new one is gone either, and the next
        // recovery may promote it. Both are left as they are.
        if (had_target && rename(bak, target) != 0)
            return PLATFORM_SD_ATOMIC_UNSURE;
        scrub_tmp(tmp);
        return -2;
    }
    if (had_target && !keep_bak)
        return platform_sd_drop_backup(name);
    return 0;
}

int platform_sd_write_atomic(const char *name, const uint8_t *buf, size_t len)
{
    return write_atomic(name, buf, len, 0);
}

int platform_sd_write_atomic_keep(const char *name, const uint8_t *buf,
                                  size_t len)
{
    return write_atomic(name, buf, len, 1);
}

int platform_sd_drop_backup(const char *name)
{
    char bak[SD_PATH_MAX];
    if (!name_ok(name) || side_path(bak, sizeof bak, name, ".bak") != 0)
        return -3;
#ifndef ESP_PLATFORM
    if (test_fail(PLATFORM_SD_TEST_FAIL_BAK_DELETE))
        return PLATFORM_SD_ATOMIC_CLEANUP;
#endif
    return remove(bak) == 0 || errno == ENOENT ? 0 : PLATFORM_SD_ATOMIC_CLEANUP;
}

// Only identical exports may replace an existing destination. The digest in
// long names is a convenience, not the data-loss guard. Scan case-insensitively
// even on the host so simulator behavior agrees with a FAT card.
int platform_sd_write_signed(const char *src, const uint8_t *buf, size_t len,
                             char *out, size_t cap)
{
    char name[SD_NAME_LEN];
    if (!buf || !len || !out ||
        platform_sd_signed_name(src, name, sizeof name) != 0 ||
        strlen(name) >= cap) return -3;
    DIR *d = opendir(SD_BASE);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    errno = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcasecmp(e->d_name, name) != 0) continue;
        char p[SD_PATH_MAX];
        if (full_path(p, sizeof p, e->d_name) != 0 || !file_matches(p, buf, len)) {
            rc = -2;
            break;
        }
        memcpy(name, e->d_name, strlen(e->d_name) + 1);
        errno = 0;
    }
    if (errno) rc = -2;
    if (closedir(d) != 0) rc = -2;
    if (rc < 0) return rc;
    // Restore an interrupted replacement before checking the destination again.
    if (recover_atomic(name) < 0) return -2;
    char p[SD_PATH_MAX];
    struct stat st;
    if (full_path(p, sizeof p, name) != 0) return -3;
    if (stat(p, &st) == 0) {
        if (!S_ISREG(st.st_mode) || !file_matches(p, buf, len)) return -2;
    } else if (errno != ENOENT) return -2;
    rc = platform_sd_write_atomic(name, buf, len);
    if (rc >= 0) memcpy(out, name, strlen(name) + 1);
    return rc;
}

int platform_sd_delete(const char *name)
{
    if (!name_ok(name)) return -3;
#ifndef ESP_PLATFORM
    if (test_fail(PLATFORM_SD_TEST_FAIL_DELETE)) return -2;
#endif
    char target[SD_PATH_MAX], tmp[SD_PATH_MAX], bak[SD_PATH_MAX];
    if (full_path(target, sizeof target, name) != 0 ||
        side_path(tmp, sizeof tmp, name, ".tmp") != 0 ||
        side_path(bak, sizeof bak, name, ".bak") != 0)
        return -3;
    int rc = 0;
    if (remove(target) != 0 && errno != ENOENT) rc = -2;
    if (remove(tmp) != 0 && errno != ENOENT) rc = -2;
    if (remove(bak) != 0 && errno != ENOENT) rc = -2;
    return rc;
}
