# KISS Signer 💋

**An offline Bitcoin signing device hidden inside a touchscreen arcade game.**

Your Bitcoin app prepares a payment. KISS shows you who gets paid and how much it costs.
You approve it on the device, and your app sends it to the Bitcoin network.
Works with Sparrow and BlueWallet. No soldering required.

> [!CAUTION]
> **Experimental beta. Use test funds only.** Never enter real recovery words or a
> real passphrase in the browser. Never send real bitcoin to simulator addresses.

**[Try the simulator](https://diybitcoin.github.io/kiss-signer/sim/)** ·
[Choose a device](#what-you-need) · [Install KISS](https://diybitcoin.github.io/kiss-signer/#install)

<p align="center"><img src="docs/media/kiss-reveal.gif" alt="Draw K, I, S, S on the Fruit Island menu to start setup" width="520"></p>

## How it works

| 1. Prepare | 2. Check | 3. Approve |
|---|---|---|
| <img src="docs/media/qr-scan.png" alt="Scan the transaction from your Bitcoin app" width="245"> | <img src="docs/media/sign-verify.png" alt="Check the recipient, amount, fee and change" width="245"> | <img src="docs/readme/use-3-qr.png" alt="Return the signed transaction by QR code" width="245"> |
| Bring a payment to KISS by QR code or microSD. | Check the address, amount, fee and what comes back to you. Stop if anything differs. | Slide to sign. Return the signed payment to your app to send it. |

[New to Bitcoin? Start with the five-minute guide.](https://diybitcoin.github.io/kiss-signer/guide.html)

## What you need

<!-- hardware:start -->
**Release 0.1.0-beta11**

| Board | Model | ESP32-P4 chip |
|---|---|---|
| [Guition 4.3in](https://www.aliexpress.com/w/wholesale-JC4880P443C.html) | `JC4880P443C` | v1.x |
| [Waveshare 3.5in](https://www.waveshare.com/esp32-p4-wifi6-touch-lcd-3.5.htm) | `ESP32-P4-WIFI6-Touch-LCD-3.5` | v1.x |
| [Guition 7in](https://www.aliexpress.com/w/wholesale-JC1060P470C.html) | `JC1060P470C` | v1.x |
<!-- hardware:end -->

Check the model and chip revision with the seller before ordering. Include a camera,
a USB-C to USB-C data cable and shipping when comparing prices. Both Guition models
need the camera turned around for scanning. Read the
[hardware guide](https://diybitcoin.github.io/kiss-signer/guide.html#hardware) first.

## Get started

**Already running beta8 or later?** Use your board's `-update.bin` on a microSD
card under **SETTINGS > DEVICE > FIRMWARE**. Slide to install, then tap **RESTART**.
[SD updates](https://diybitcoin.github.io/kiss-signer/guide.html#sdupdate) keep your keys and settings.

> [!WARNING]
> **USB installation erases the device, including its keys.** Use an empty board.
> If updating beta7 or earlier, verify your recovery words and passphrase first.

1. **Install in your browser.** Open the [installer](https://diybitcoin.github.io/kiss-signer/#install)
   in desktop Chrome or Brave. Connect your board by USB-C, choose the exact model,
   read the warning and select **Connect and install**.
2. Unplug, wait three seconds and reconnect. Draw **K I S S** on the game menu, lifting between letters.
3. Follow [Create your keys](https://diybitcoin.github.io/kiss-signer/guide.html#firstboot)
   on the device using fresh practice keys. Check your backup before continuing.

## Using KISS

Under **KEYS > PAIR COORDINATOR**, share your public keys with
Sparrow or BlueWallet. The app can show your balance without the signing key.

- **Receive** — verify the receiving address on KISS before sharing it.
- **Send** — review every recipient, amount and fee on KISS before signing.
- **Practice** — [receive and send test coins with Sparrow](https://diybitcoin.github.io/kiss-signer/guide.html#roundtrip).

## Protect your backup

Write your recovery words in order on paper. Keep your exact passphrase separately.
A typo opens different keys without an error. Check the eight-character
fingerprint on the home screen each time.

This beta leaves internal flash unencrypted. A device-bound SD card is no substitute for
a backup. [Compare storage options](https://diybitcoin.github.io/kiss-signer/guide.html#storage)
and read the [security limitations](SECURITY.md).

## Features

- Single-signature Bitcoin transactions. Use 12 or 24 recovery words and a passphrase.
- QR codes or microSD for offline signing. Optional encrypted backups.
- Camera and touch input, dice, coins or blind draw for creating recovery words.
- On-device explanations and transaction checks. Tap **?** for help.

## Advanced users

<details>
<summary>Verify and install offline</summary>

1. From the [release matching your device](https://github.com/DIYbitcoin/kiss-signer/releases),
   download `kiss-signer-VERSION-offline.zip`, its signature
   `kiss-signer-VERSION-offline.zip.asc` and the key `kiss_signer_pgp.asc`.

2. Verify in [Sparrow](https://sparrowwallet.com): Tools → Verify Download,
   pick `kiss_signer_pgp.asc` as Public Key and the zip's `.asc` as
   Signature. It must say Ready to install, and Signed By must show this
   fingerprint when you hold the pointer over it:

   `166A CBF3 7786 FCEA A694  96DE 886F 1BFE B84E F1C0`

   It must also match the fingerprint on the
   [@KISS_signer](https://x.com/KISS_signer) profile on X, which is not on GitHub.

3. Unzip it, double click `serve.command` (macOS) or `serve.bat` (Windows),
   or run `./serve.sh` (Linux). Open the `http://localhost` address it shows
   in Chrome or Brave, pick your board and click **Connect and install**. No
   network is needed from here.

4. Unplug, wait 3 seconds, plug back in.

The [guide](https://diybitcoin.github.io/kiss-signer/guide.html#offline) has
each step with the warnings you may see. Prefer a terminal? Its
[command line](https://diybitcoin.github.io/kiss-signer/guide.html#esptool)
topic flashes the files with esptool.

</details>

<details>
<summary>Build from source</summary>


Use Docker for the build and Python 3 for the comparison. Check out the release commit listed in the release notes before building.
`KISS_UNSIGNED=1` builds without the release key, so you get the same firmware
without its signatures.

```sh
KISS_UNSIGNED=1 tools/build_release.sh                   # Guition 4.3in
KISS_UNSIGNED=1 KISS_BOARD=ws35 tools/build_release.sh   # Waveshare 3.5in
KISS_UNSIGNED=1 KISS_BOARD=jc1060 tools/build_release.sh # Guition 7in
```

Each board writes to its own `build-release*` folder. Run the comparison tool from a current development checkout against that folder. Substitute the downloaded filename and the corresponding build directory.

```sh
python3 tools/check_repro_match.py --release kiss-signer-VERSION.bin build-release
```

It passes when the download is your build plus the release signatures, which
only the release key can make. It allows the few bytes that differ between
computers (a hash of the debug data), and nothing else. If you built a
different commit from the release's, it says which commit to check out.

</details>

<details>
<summary>Formats and development builds</summary>

BIP39, native SegWit (BIP84), nested SegWit (BIP49), legacy (BIP44),
PSBT over BC-UR or microSD, and watch-only descriptors or zpubs.
BBQr is unsupported. See the [roadmap](docs/ROADMAP.md) for Silent Payments
and hardware validation status.

The [development walkthrough](docs/walkthrough.md) and
[unsigned test builds](https://diybitcoin.github.io/kiss-signer/test/) preview
unreleased changes. Availability does not establish hardware validation.

</details>

[Release notes](https://github.com/DIYbitcoin/kiss-signer/releases) · [Full changelog](CHANGELOG.md) · [Technical specifications](docs/specs/README.md)

## Community

[Telegram](https://t.me/KISS_signer) for help · [X](https://x.com/KISS_signer) for news ·
[Report a bug](https://github.com/DIYbitcoin/kiss-signer/issues/new/choose) · [Contribute](CONTRIBUTING.md)

Report security issues privately to **diybitcoin@protonmail.com**.
Never post recovery words, passphrases, private QR codes or private transaction data.

Inspired by [Bowser](https://github.com/arcbtc/bowser-bitcoin-hardware-wallet).
[MIT license](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md)
