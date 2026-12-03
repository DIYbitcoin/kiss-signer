// SD card platform seam. Device: SDMMC slot 0 (CLK 43 / CMD 44 / D0-D3
// 39-42, IO MUX, card powered from on-chip LDO 4). The Guition JC4880P443C
// and the Waveshare 3.5in are wired identically here, so both boards share
// this file; the wiring was taken from each vendor's own board BSP. Sim: a
// host directory, so the whole Sign flow runs headless.
#pragma once
#include <stdint.h>
#include <stddef.h>

#define SD_NAME_LEN 64

// Room for the mount point in front of a name, with slack. Every path buffer in
// platform_sd.c used to be SD_NAME_LEN + 16 or + 24, which was room for
// "/sdcard" and for "/tmp/simsd" and for nothing else. That held until the host
// build's card moved under KISS_SIM_TMP: a longer root silently truncated the
// longest fixture name, three walk stops opened nothing, and the screens they
// photographed were correct pictures of the wrong thing. So the bound is stated
// once, generously, and full_path REFUSES rather than truncating.
#define SD_PATH_MAX (SD_NAME_LEN + 192)

int  platform_sd_mount(void);      // 0 = mounted (idempotent)
void platform_sd_unmount(void);

// Hot-plug poll for the home screen. 1 = a card is present (and now mounted),
// 0 = absent. Cheap when a card is already mounted (just checks it's still
// there); attempts a mount when none is, so it also detects a fresh insert.
int  platform_sd_probe(void);

// Fill names[] with *.psbt files (unsigned first, signed second, A-Z within
// each group; dotfiles skipped). Returns count, <0 on error. When the card
// holds more than max, the FIRST max in that same order are kept -- never a
// directory-order arbitrary subset -- and *total (optional) carries the real
// count so the caller can say some are missing rather than showing a shorter
// card than the one in the slot.
int  platform_sd_list_psbt(char names[][SD_NAME_LEN], int max, int *total);
int  platform_sd_read(const char *name, uint8_t *buf, size_t max, size_t *len);
int  platform_sd_write(const char *name, const uint8_t *buf, size_t len);

// Shared export naming and writing. Long source names retain a readable prefix
// plus a digest of the full name. Existing exports with different bytes are
// refused; callers must retain the signature and offer retry/QR recovery.
// out may alias src and receives the actual filename only on success.
int platform_sd_signed_name(const char *src, char *out, size_t cap);
int platform_sd_write_signed(const char *src, const uint8_t *buf, size_t len,
                             char *out, size_t cap);

// The device's own signed outputs (*-signed.psbt), in one directory pass.
//
// names/mark/n: mark[i] becomes 1 when names[i]'s "-signed.psbt" sibling is on
// the card. It reads the DIRECTORY rather than names[], and that is the whole
// point of the function. platform_sd_list_psbt keeps only the first `max` names
// in sort order and unsigned names sort first, so a card holding more unsigned
// files than the window has signed siblings the array never saw. Cross checking
// the array would answer "not signed" for files that are -- which is exactly the
// bug this exists to fix, reintroduced one layer down.
//
// del removes every signed output, via platform_sd_delete so interrupted-write
// sidecars go with it. Nothing that is not named *-signed.psbt is ever touched:
// an unsigned PSBT has no way to match the predicate.
//
// Returns how many signed outputs were found (removed, when del), <0 if the card
// could not be read. Requires an already mounted card.
int  platform_sd_signed_scan(char names[][SD_NAME_LEN], uint8_t *mark,
                             int n, int del);

// Just the signed outputs, A-Z, for the screen that removes them one at a time.
// Same reason it reads the directory rather than filtering the list: with more
// unsigned files than the list window holds, the signed ones are not in it.
int  platform_sd_list_signed(char names[][SD_NAME_LEN], int max, int *total);

// Firmware images, A-Z, same dotfile and window rules as list_psbt. The suffix
// is the ONLY thing checked here: a name carries no authority, so the gate on a
// firmware image is its header and its signature, not what it is called.
int  platform_sd_list_firmware(char names[][SD_NAME_LEN], int max, int *total);

// KEF backup envelopes (*.kef), same rules again. The name proves nothing:
// the file's bytes must parse as an envelope and the password must open it,
// so a mislabeled file simply fails the same vague way a corrupt one does.
int  platform_sd_list_kef(char names[][SD_NAME_LEN], int max, int *total);

// Streaming read, because a firmware image is megabytes and platform_sd_read
// wants the whole file in a caller buffer. Open reports the size up front so a
// caller can refuse an image too big for the slot before reading a byte of it.
//
// read_chunk returns 0 and sets *got, with *got == 0 meaning end of file. A
// short read is NOT an error: FAT over SDMMC returns what it has. Anything that
// is a real failure -- the card pulled mid read is the one that matters --
// comes back < 0, and the caller must treat a partial image as no image.
typedef struct platform_sd_file platform_sd_file;
platform_sd_file *platform_sd_open(const char *name, size_t *len);
int  platform_sd_read_chunk(platform_sd_file *f, uint8_t *buf, size_t max, size_t *got);
void platform_sd_close(platform_sd_file *f);

// What is in the slot, as numbers: filesystem capacity and free space, plus
// the card's own CID product name. Mounts if needed; <0 = no card or it could
// not be read. Sim: a fixed 32 GB class total with free = total minus the fake
// card's bytes, so the figures are stable within a walk, and the name "SIMSD".
typedef struct {
    uint64_t total_bytes;
    uint64_t free_bytes;
    char     name[8];        // CID PNM is 5 chars in an 8 byte field
} platform_sd_info_t;
int  platform_sd_info(platform_sd_info_t *out);

// Secret-bearing callers use the atomic form. It writes and verifies a sibling
// temporary file before switching names, keeping the previous file recoverable
// until the replacement is durable. delete also removes interrupted-write
// sidecars. Both require an already mounted/present card.
#define PLATFORM_SD_ATOMIC_CLEANUP 1   // target committed; stale sidecar remains
// Failed, but the new file and the previous one were both left aside, so the
// next read's recovery promotes the new one: treat it as possibly written.
#define PLATFORM_SD_ATOMIC_UNSURE (-4)
int  platform_sd_write_atomic(const char *name, const uint8_t *buf, size_t len);
// The same, except the previous file stays beside the new one as name.bak,
// for a caller that keeps it until its own read of the new file succeeds:
// platform_sd_read_as_is reads the file without the recovery every other read
// runs first (which removes a .bak beside a present file), and
// platform_sd_drop_backup removes it (0, or PLATFORM_SD_ATOMIC_CLEANUP).
int  platform_sd_write_atomic_keep(const char *name, const uint8_t *buf,
                                   size_t len);
int  platform_sd_read_as_is(const char *name, uint8_t *buf, size_t max,
                            size_t *len);
int  platform_sd_drop_backup(const char *name);
int  platform_sd_delete(const char *name);       // absent file is success

#ifndef ESP_PLATFORM
// Native-test fault seam. The simulator never calls these, so its default is a
// present, working card. Flags are consumed by the next matching operation.
#define PLATFORM_SD_TEST_FAIL_READ    (1u << 0)
#define PLATFORM_SD_TEST_FAIL_WRITE   (1u << 1)
#define PLATFORM_SD_TEST_FAIL_RENAME  (1u << 2)
#define PLATFORM_SD_TEST_FAIL_DELETE  (1u << 3)
#define PLATFORM_SD_TEST_FAIL_BAK_DELETE (1u << 4)
#define PLATFORM_SD_TEST_FAIL_PROMOTE (1u << 5)
#define PLATFORM_SD_TEST_FAIL_PROBE   (1u << 6)  // the .bak probe errs
void platform_sd_test_set_present(int present);
void platform_sd_test_fail_next(unsigned flags);
// Let n matching operations pass before the armed flag fires, so a fault can
// be aimed at the second write of a multi-file sequence.
void platform_sd_test_fail_skip(int n);
// How many atomic writes have been attempted, for tests that a path must not
// write at all.
int  platform_sd_test_writes(void);
#endif
