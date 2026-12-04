# KISS Signer 0.1.0-beta11

> **Beta:** do not trust this release with meaningful funds yet.

Firmware for the Guition 4.3in, Waveshare 3.5in and Guition 7in. Every image here is for ESP32-P4 v1.x chips; a board
with a v3.x chip needs the [test installer](https://diybitcoin.github.io/kiss-signer/test/) instead.

## Install

Easiest: open the [install page](https://diybitcoin.github.io/kiss-signer/) in Chrome or Brave, plug the board in
over USB, pick your board and press the button.

Already on beta8 or later? Copy your board's SD card update file (table below)
to the root of a card, then on the device open SETTINGS → FIRMWARE and hold to
install. This keeps your seed words and settings.

Coming from beta7 or earlier? Use the install page. It erases the whole chip,
seed words included, so have your seed words and passphrase on paper first.

The guide also covers flashing from a computer with
[no internet](https://diybitcoin.github.io/kiss-signer/guide.html#offline) and from the
[command line](https://diybitcoin.github.io/kiss-signer/guide.html#esptool).

## Files

| Board | Flash over USB | SD card update |
| --- | --- | --- |
| Guition 4.3in (JC4880P443C) | `kiss-signer-0.1.0-beta11.bin` | `kiss-signer-0.1.0-beta11-update.bin` |
| Waveshare 3.5in (ESP32-P4-WIFI6-Touch-LCD-3.5) | `kiss-signer-0.1.0-beta11-ws35.bin` | `kiss-signer-0.1.0-beta11-ws35-update.bin` |
| Guition 7in (JC1060P470C) | `kiss-signer-0.1.0-beta11-jc1060.bin` | `kiss-signer-0.1.0-beta11-jc1060-update.bin` |

Also here: `SHA256SUMS` with its signature `SHA256SUMS.asc`, the release key
`kiss_signer_pgp.asc`, `release.json` for tools, and `kiss-signer-0.1.0-beta11-offline.zip` with its
`.asc`, the install page and firmware in one file for a computer with no
internet.

## Verify

```sh
gpg --import kiss_signer_pgp.asc
gpg --verify SHA256SUMS.asc SHA256SUMS
# expect fingerprint: 166ACBF37786FCEAA69496DE886F1BFEB84EF1C0

shasum -a 256 --ignore-missing -c SHA256SUMS
# Linux: sha256sum --ignore-missing -c SHA256SUMS

# the offline zip carries its own signature
gpg --verify kiss-signer-0.1.0-beta11-offline.zip.asc kiss-signer-0.1.0-beta11-offline.zip
```

SHA256 of each Flash over USB file:

- Guition 4.3in: `0078184abe4021b1dcecbf80b8f2092d866a5ecb8494342e40a441c3f664abeb`
- Waveshare 3.5in: `7bf8ff09826a71c3ce8fa758aa6d9276d80c1c4df9fbf365300167500c02a2f4`
- Guition 7in: `e2c4cb72ab4faa5ff3591667abfffff028ea4f211f66330d45e81baa3855ffa5`

Release commit: `9f63c65c`

## What changed

Two more boards. The same signer now runs on the Waveshare 3.5in and the
Guition 7in as well as the Guition 4.3in, from one set of screens scaled to
each glass, and the install page asks which one you have. Around that, a
signature that could not get out is kept instead of lost, the sign screen says
which outputs are yours, a send to yourself shows how much of it the fee takes,
the device refuses an update built for another board, and Hungarian joins as
the twenty second language.

Updating a beta10 device from the card: take your own board's `-update.bin`.
Beta10 does not check which board a file is for; if the screen stays dark after
a wrong one, power it off and on and it goes back to beta10.

### 🔒 Security

- Align ECDSA signing with the BIP461 draft
- Refuse an update built for the other board
- Show what each source gave the seed

### ✨ New features

- Lay out every screen for the 3.5in's canvas
- Add a setting that turns the screen upside down
- Keep a signature that could not get out
- Give PAIR COORDINATOR tabs and one card
- Say which outputs are mine on the sign screen
- Add Hungarian as the twenty-second locale
- Add the 3.5in board profile
- Show the camera preview on the 3.5in
- Add the Guition 7in board
- Run the camera on the 7in
- Show the battery on the 3.5in's home
- Show the fee share for a send to self

### 🐛 Bug fixes

- Drop the QR widgets when their screen goes
- Shut the explainer on BACK, not the page
- Land RECEIVE past what is used, not what was read
- Stop the pair note breaking onto a lone full stop
- Fit the Norwegian loop hint at reading size
- Put the pairing QR back to its full size
- Leave nothing on the card when a write rolls back
- Retry the channel that failed, not the source
- Read the card again from a firmware refusal
- Tell a failed check from an empty search
- Keep three controls on one band clear of each other
- Give the arrow action the gap it draws
- Start a swipe where the finger lands

Plus 171 smaller changes to screens, docs and tests, listed in the [full changelog](https://github.com/DIYbitcoin/kiss-signer/blob/v0.1.0-beta11/CHANGELOG.md).
