# Roadmap

Every feature, and whether it ships today. Status describes the normal beta
firmware unless a row says otherwise.

Legend: **done** shipped and tested · **partial** works with caveats ·
**gated** built but deliberately unavailable · **planned** not started.

"Tested" here means the desktop suite in `sim/` passes against reference
vectors. Nobody outside the project has reviewed any of it. See
[`docs/security-plan.md`](security-plan.md).

## Signing

KISS is a single-sig signer. Multisig is out of scope and is not planned.

| Feature | Status | Notes |
|---|---|---|
| Single sig Native SegWit (BIP84) | done | `m/84h/0h/0h`, testnet on `84h/1h` |
| Single sig Nested SegWit (BIP49) | done | `m/49h/0h/0h`, chosen under address type |
| Single sig Legacy (BIP44) | done | `m/44h/0h/0h`, chosen under address type |
| PSBT over animated QR (BC-UR) | done | Both directions |
| PSBT over SD card | done | Writes `<name>-signed.psbt` beside the source |
| On-device re-derivation of every output | done | Change verified, not trusted |
| High fee and dust cautions | done | Acknowledged, never blocking |
| RBF disclosure | done | On the sign screen, with a card saying which answer it is |
| Locktime disclosure | done | In DETAILS, with a plain words note |
| Silent Payments receive (BIP352) | done | Address, plus scan key export behind a deliberate hold |
| Silent Payments send (BIP375) | done | Destination derived on the device, DLEQ proof generated and verified |
| Silent Payments spend (BIP376) | done | Both Y parities; a tweak that does not reproduce the on-chain key is refused |
| Silent Payments scan key export (BIP392) | done | `sp(spscan)` descriptor |
| Taproot key path wallet | planned | P2TR appears today only on the Silent Payments path |
| Message signing | planned | |

Silent Payments is implemented in both directions and every vector in
`sim/test_sp.c` passes, cross-checked against the embit SP fork, including the
BIP374 DLEQ vectors and a Sparrow-generated fixture. The whole loop has run on
this hardware on signet and Mutinynet: sending to a silent payment address,
finding the payment, spending it, and silent payment change, with every
transaction on chain in
[kiss-bdk's proof](https://github.com/kkdao/kiss-bdk/blob/main/docs/proof.md).
Sparrow supports both halves for airgapped signers: BIP375 sending since 2.4.0,
receiving wallets since 2.5.0. Silent Payments has also been tested through
Sparrow on signet. Not tested on mainnet yet; no outside review.

## Silent Payment interoperability

- **In progress:** automated offline round trips with kiss-bdk using the real
  C signer and independent Rust proof, output and signature verification.
  See [the test bridge](../sim/SP_INTEROP.md). This does not exercise device UI
  or transport.
- **Planned:** a KISS adapter and single-signer BIP375/BIP376 scenarios in
  [bip375-interop](https://github.com/macgyver13/bip375-interop), with pinned
  [SPDK](https://github.com/macgyver13/spdk) and Caravan validators. Require
  explicit validator success and transaction-intent checks, including rejected
  mutations; a harness exit code alone is insufficient evidence.
- Multiparty signing remains unsupported. The signer requires ownership of
  every input and replaces incoming shares/proofs; do not advertise compatibility
  with the harness's additive multisigner merge contract.
- Track the [index-server specification](https://github.com/silent-payments/BIP0352-index-server-specification)
  in kiss-bdk. Scanning and server compatibility belong to the coordinator;
  the offline signer does not need a network client.

## Keys and storage

| Feature | Status | Notes |
|---|---|---|
| BIP39 generation, 12 or 24 words | done | 128 or 256 bits of entropy plus checksum |
| Camera plus hardware TRNG entropy | done | The camera hash is mixed with `esp_fill_random`, neither source decides alone |
| Restore by typing words | done | |
| Restore from an encrypted backup | done | The locked QR or a `.kef` file, both under the backup password |
| Restore by SeedQR | removed | A bare seed square is a seed to whoever photographs it, and this signer never wrote one |
| Passphrase, typed or scanned per session, never stored | done | Every passphrase is valid, so there is no wrong passphrase error |
| Encrypted passphrase QR | done | For seed words kept on plain paper. The signer encrypts the seed words or the passphrase for a set of keys, one or the other |
| Backup verification against paper | done | Reports a mismatch by word position, never shows the stored words |
| FLASH storage | done | **Not encrypted in the normal beta**, so a chip dump reveals the words |
| SD CARD storage | done | Sealed to a device key, so the card alone is inert |
| AMNESIC storage | done | RAM only, cleared on lock or power off |
| Duress signer | done | See the note below, the direction is the opposite of what you might expect |

**How the duress signer actually works**, because it is easy to state backwards.
Drawing plain KISS opens the **decoy**: a real, working, funded signer with no
passphrase prompt at all. The owner's real signer lives behind KISS plus one
extra configured stroke, and only that path reaches the passphrase keyboard.
This is deliberate. A passphrase field on screen is itself a tell, and a
KISS-branded device where drawing KISS does nothing is more suspicious than one
that opens a modest set of keys. See `main/kiss_duress.h`.

## Platform and security

| Feature | Status | Notes |
|---|---|---|
| No radio in the release build | done | The link fails if any radio or networking object appears |
| ESP32-C6 held in reset from the moment KISS starts | done | Every boot, pad latched |
| Reproducible builds | done | CI rebuilds and hashes must match |
| GPG signed releases | done | `SHA256SUMS.asc`, regenerated by `tools/make_web_release.sh` |
| minisign second signature | optional | Emitted when the key exists; `release.json` reports honestly which signatures are present |
| Installer artifacts gated on VERSION | done | `tools/check_installer_version.py` in CI |
| Firmware update from the SD card | done | `main/kiss_fw.c`. The running app verifies the image's signature with its own key before the slot is made bootable, and newest wins so a correctly signed older build cannot be offered as the update |
| Post quantum firmware signature | done | A second signature over the same image, SLH-DSA-SHA2-128s (FIPS 205), checked alongside the secp256r1 one and never instead of it. `main/kiss_pqsig.c`, `components/slhdsa`. Verifying costs about 2100 SHA-256 compressions on the P4's held accelerator. It does not make a post quantum bitcoin signature and nothing can: BIP-360 merged without them |
| Flash encryption, RELEASE mode | in progress | Build profile complete, hardware testing underway. First boot burns eFuses and cannot be undone. Staged plan: [`docs/specs/flash-encryption-secure-boot-rollout.md`](specs/flash-encryption-secure-boot-rollout.md) |
| NVS encryption | in progress | Ships with the same encrypted profile, since the words live in NVS |
| OTA rollback | done | A slot installed from the card stays on trial until this boot proves it can sign, draw, take touch and open storage; anything that reboots first hands the device back to the firmware that worked |
| Anti-downgrade | follows flash encryption | Not a separate feature. RELEASE mode disables serial reflashing, and a device that cannot be reflashed cannot be downgraded |
| Downgrade warning on screen | planned | Record the highest version ever run in NVS, say so on the home screen if an older one boots |
| Secure boot v2 | planned | Burned in the SAME pass as flash encryption, not after it: the release lane has no OTA partition and refuses serial reflash after first boot, so a board that took flash encryption alone can never be given a signed bootloader. Staged plan, shared with flash encryption: [`docs/specs/flash-encryption-secure-boot-rollout.md`](specs/flash-encryption-secure-boot-rollout.md) |
| Release hashes signed by the device itself | planned, post v1 | A bitcoin message signature from a KISS device, so the signer vouches for its own firmware. See [`docs/installer/SIGNING.md`](installer/SIGNING.md) |
| External security audit | planned | Not scheduled |

## Interface

| Feature | Status | Notes |
|---|---|---|
| 16 locales, 14 languages | done | Latin, Cyrillic, ja, ko, zh. Spanish and Portuguese have regional variants |
| Screenshots generated from firmware | done | `tools/gen_docs_shots.sh`, CI fails on drift |
| Text fit report gates the build | done | `sim/fitcheck.c` covers body, title, row and sub-line budgets; overlapcheck's FIT question reports when `wt_note_fit` gives up and sets font14 |
| Text overlap gate | done | `sim/overlapcheck.c`, nine questions per stop, three shrink-only backlogs, run by `sim/run_overlapcheck.sh` |
| Accent themes | done | MONO, GREEN, CYPHERPINK, ORANGE. Status colours are never themed |
| Browser installer | done | The install page hashes the image against the release before it offers the button |

## Hardware

| Target | Status | Notes |
|---|---|---|
| Guition JC4880P443C, 4.3in, 800x480 | done | |
| Waveshare ESP32-P4-WIFI6-Touch-LCD-3.5, 3.5in, 480x320 | done | The battery mark on the home screen shows only with a cell fitted, and has not yet been seen with one |
| Guition JC1060P470C, 7in, 1024x600 | done | |
| Waveshare ESP32-P4-WiFi6-Touch-LCD-5, 5in, 720x1280 | test builds | On `develop`; separate v1.x and v3.x images on the test page, not in beta11 |
| Waveshare ESP32-P4-WiFi6-Touch-LCD-4.3, 4.3in, 480x800 | test builds | On `develop`; separate v1.x and v3.x images on the test page, not in beta11 |
| ESP32-P4 chip revision v3.x | development support | Beta11 is v1.x only. The test page offers v3.x images for Waveshare 3.5in, 4.3in and 5in; its installer detects the chip before choosing an image |

The [test page](https://diybitcoin.github.io/kiss-signer/test/) lists the
revisions covered by each available build. These builds are unsigned and
separate from beta11. The 3.5in v3.x build passed compilation and installer
image checks; it has not yet been tested on physical hardware. Availability
of a build alone does not establish hardware validation for other combinations.

## Known gaps

- **The normal beta does not encrypt flash.** Keys in FLASH are extractable by
  someone with the device and the right equipment. Use AMNESIC, or SD, or wait
  for the encrypted build, for anything that matters.
- **15 of the 16 locales have not been read by a native speaker.** The English
  copy is reviewed; the rest is machine-written against a term glossary. One
  screen carries a security caveat that a translation can quietly turn into a
  reassurance. See [`i18n/GLOSSARY.md`](../i18n/GLOSSARY.md).
- **No audit.** Nobody outside the project has reviewed the signing path, the
  PSBT parser, or the BIP39 and BIP352 implementations.
- **No secure boot**, so an attacker with prolonged physical access to an
  unencrypted device can flash modified firmware and the interface will look
  identical. See [`docs/security-plan.md`](security-plan.md).
- **Beta11 does not support v3.x ESP32-P4 chips.** Separate development
  images are available for the Waveshare boards listed above; hardware
  validation remains distinct from build and installer checks.
- **Silent Payments is proven on test networks only.** The full loop ran on
  signet through kiss-bdk; Sparrow has also been tested on signet. Not tested
  on mainnet yet.
