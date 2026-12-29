# KISS Signer 0.1.0-beta11

> **Experimental beta. Use test funds only.** Never enter real recovery words or a real passphrase in a browser.

## What's new

KISS now runs on the Waveshare 3.5in and Guition 7in as well as the Guition 4.3in. Pick your model in the installer. The payment screen makes it easier to spot change returning to you. If you cannot export a signature right away, the signer keeps it so you can try again.

Beta11 checks that an update matches your board. When updating from beta10, double-check the filename yourself. Beta10 lacks that check.

All 199 changes are listed in the [full changelog](https://github.com/DIYbitcoin/kiss-signer/blob/v0.1.0-beta11/CHANGELOG.md).

## Should I update?

This release is for people testing the Guition 4.3in, Waveshare 3.5in and Guition 7in. Check your model and chip revision before installing. If they do not match, stop.

## Known limitations

Supported ESP32-P4 boards and chip revisions — Guition 4.3in (v1.x), Waveshare 3.5in (v1.x), Guition 7in (v1.x). Internal flash is unencrypted. [Unsigned development builds](https://diybitcoin.github.io/kiss-signer/test/) are separate.

## How to update

Already on beta8 or later? Copy your board's SD card update file (table below) to the root of a card, then on the device open SETTINGS → DEVICE → FIRMWARE and slide to install. This keeps your seed words and settings.

New board or beta7 and earlier? **USB installation erases the device, including keys.** Verify your backup first. Open the [installer](https://diybitcoin.github.io/kiss-signer/#install) in desktop Chrome or Brave and use a USB-C to USB-C data cable.

The offline zip below includes the guide for this version. For the current release, [open the beginner guide](https://diybitcoin.github.io/kiss-signer/guide.html).

The guide also covers flashing from a computer with [no internet](https://diybitcoin.github.io/kiss-signer/guide.html#offline) and from the [command line](https://diybitcoin.github.io/kiss-signer/guide.html#esptool).

## Files

| Board | Flash over USB | SD card update |
| --- | --- | --- |
| Guition 4.3in (JC4880P443C) | `kiss-signer-0.1.0-beta11.bin` | `kiss-signer-0.1.0-beta11-update.bin` |
| Waveshare 3.5in (ESP32-P4-WIFI6-Touch-LCD-3.5) | `kiss-signer-0.1.0-beta11-ws35.bin` | `kiss-signer-0.1.0-beta11-ws35-update.bin` |
| Guition 7in (JC1060P470C) | `kiss-signer-0.1.0-beta11-jc1060.bin` | `kiss-signer-0.1.0-beta11-jc1060-update.bin` |

Also here: `SHA256SUMS` with its signature `SHA256SUMS.asc`, the release key `kiss_signer_pgp.asc`, `release.json` for tools, and `kiss-signer-0.1.0-beta11-offline.zip` with its `.asc`, the install page and firmware in one file for a computer with no internet.

## Verify

In [Sparrow](https://sparrowwallet.com): Tools → Verify Download, then Browse… beside Public Key for `kiss_signer_pgp.asc` and beside Signature for `SHA256SUMS.asc` (or `kiss-signer-0.1.0-beta11-offline.zip.asc`). It must say Ready to install, and holding the pointer over Signed By must show the fingerprint `166A CBF3 7786 FCEA A694  96DE 886F 1BFE B84E F1C0`, which must also match the one on the [@KISS_signer](https://x.com/KISS_signer) profile on X, off GitHub.

SHA256 of each Flash over USB file:

- Guition 4.3in: `0078184abe4021b1dcecbf80b8f2092d866a5ecb8494342e40a441c3f664abeb`
- Waveshare 3.5in: `7bf8ff09826a71c3ce8fa758aa6d9276d80c1c4df9fbf365300167500c02a2f4`
- Guition 7in: `e2c4cb72ab4faa5ff3591667abfffff028ea4f211f66330d45e81baa3855ffa5`

Release commit: `9f63c65c`
