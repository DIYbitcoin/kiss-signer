# Security plan

What protects a KISS Signer today, what is planned, and what is deliberately
out of scope. Written so a reader can tell the three apart.

To report a vulnerability rather than read about the design, see
[SECURITY.md](../SECURITY.md).

> **On the normal beta firmware, none of the hardening below is active.**
> Treat a beta device as a hot wallet with a good interface.

## Threat model

KISS is an airgapped single sig signer. It defends against:

- **A compromised coordinator.** The online wallet builds the PSBT. KISS
  re-derives every output, the fee and all change on its own screen, so a
  swapped recipient or an inflated fee is visible before signing.
- **A compromised computer or phone.** Nothing but a QR image or an SD file
  crosses the gap. No USB data path is used in normal operation, except to a
  YubiKey the owner set up as part of the way in (below), which is asked one
  question and answers yes or no.
- **Network attackers.** There is no network. The release build fails to link
  if any radio or networking symbol appears, and the ESP32-C6 radio
  coprocessor is held in reset from the moment KISS starts, on every boot.
  Before that, at power on, it may briefly run its factory firmware.
- **Casual physical inspection.** The device boots into a playable arcade game,
  and the signer is behind a gesture. See the deniability section below, which
  is worth reading carefully because the design is the opposite of what most
  people assume.
- **Losing an SD card.** In SD mode the words are sealed to a device key, so
  the card on its own is inert.

It does **not** defend against:

- **Physical extraction of the flash**, on the normal beta. See phase 1.
- **A modified firmware image being written to your device.** Secure boot is on
  the roadmap, not shipped. See phase 2.
- **Someone holding both the device and the SD card.** Closing that is what
  flash encryption adds, by protecting the device key at rest.
- **Supply chain compromise of the device itself.**
- **An attacker who has both your recovery words and your passphrase.**

### What the camera may bring in

A secret a camera can read is a secret a photo can take, so nothing readable
should be lying around:

- **Seed words** come in by typing, or as an encrypted backup (a QR or a
  `.kef` file) with its password. A plain seed QR is refused, whether a
  SeedQR, a CompactSeedQR or a QR of the words as text, and the signer never
  writes one. The paper with the seed words is typed in once and then stored
  out of reach.
- **A passphrase** comes in by typing, or as an encrypted QR with its
  password. A plain passphrase QR is still read, behind a warning, because
  other signers make them. The encrypted passphrase QR says in its name
  that it holds a passphrase, and restore refuses it: a passphrase of 16 or
  32 characters would otherwise load as seed words nobody chose.
- **One or the other.** For a set of keys the signer encrypts the seed words
  or the passphrase, not both, because both means two passwords to keep.
  Asking for the second one stops once and offers to switch. The signer
  remembers which one it made only where its storage is encrypted; on a
  normal beta it knows until the power goes, and in AMNESIC mode it keeps no
  record at all, so there the rule is carried by the words on the screen.

**One key is one key.** Everything above assumes the wallet lives behind this
device alone. A signer can prove its randomness, pin its nonces and re-derive
every output, and none of that saves an owner from a lost paper backup or a
firmware image nobody caught. That is the limit of the shape, not a bug to fix
here. If losing the amount would hurt, hold it behind more than one key, a
multisig across vendors or a timelocked policy, so that no single device and no
single mistake is the whole story. KISS is built to be one good key in that set.

## Deniability, stated in the right direction

This is easy to describe backwards, so it is spelled out.

Drawing plain **KISS** on the game menu opens the **decoy** wallet: the same
recovery words with an empty passphrase. It is a real, working, funded signer.
It pairs with a coordinator and it signs, because a wallet that cannot do those
things is not a story anyone would believe. It asks for **no passphrase at all**.

The owner's real wallet is behind **a drawing of the owner's own**, made with a
finger at setup (1337, initials, a shape), and only that drawing ever brings up
the passphrase keyboard. It is
matched by its shape and its exact number of strokes, and only when the owner
taps the screen once after it. Shape alone cannot tell a finished drawing from
KISS paused partway, so without the tap a pause in KISS could reach the
keyboard; nobody drawing KISS taps after it. KISS opens the decoy whatever
drawing is set, and a drawing that could read as both opens the decoy; KISS is
read on the whole drawing, the tap included. Setup refuses a drawing that reads
as KISS, holds KISS in any run of its strokes, or reads as KISS with one tap
to its right (K, I, S and a dot where the last S goes). That tap is a
sample: a drawing that reads as KISS only with a tap placed elsewhere passes
setup and, tapped there, opens the decoy, which fails safe. A
drawing is judged whole: a stroke that went wrong spoils it, and the owner
waits about three seconds for the cover to forget it and draws it again.

The reasoning: a passphrase field on screen is itself a tell. It proves there is
something being left out of it, and you can never demonstrate that the
passphrase you gave was the last one. A KISS-branded device where drawing KISS
does nothing is also more suspicious than one that opens a modest wallet. So the
obvious gesture, the one a researched attacker would try, lands somewhere
plausible and complete.

The owner's drawing is a door, not a key. Drawing it only shows the keyboard, and the
passphrase typed there decides which keys open. So drawing a new one, which
anyone in the decoy can do from SETTINGS > SECURITY > WAYS IN, opens nothing
new, and an owner who forgets theirs draws KISS and draws another. That
page is the same in both signers and never says which one it is in.

On a signer with seed words, a drawing it recognises waits a short quiet
moment after the finger lifts before anything opens, the same whether or not an
owner's drawing is set, so how fast a screen arrives does not say whether there is one.
(The two tap shortcut on testnet opens at once, and an SD card being checked
can add its own delay.) The decoy's keys start deriving as soon as either drawing is seen, so
the decoy opens on the same beat whichever one it was.

**A YubiKey, optional.** With one set, the owner's drawing opens the passphrase keyboard
only when the owner's YubiKey proved itself when it was plugged in and was
still there at the signer's last look, about four times a second, so a key
pulled out can still count for that moment; without it the
drawing opens the decoy, on the same beat as KISS, and no screen mentions a
YubiKey. Someone who learned the drawing, or forced the owner to draw it, still
lands in the decoy. It chooses which signer opens and encrypts nothing: a lost
YubiKey is removed with the passphrase backup, and the seed words plus the
passphrase restore everything anywhere.

The limits are worth stating:

- This defends against inspection and coercion by someone who does not know
  the design. It does not defend against an attacker who has read this page,
  knows there is a second way in, and is willing to keep asking. Nothing on a
  device can.
- With a YubiKey set, someone in the decoy can set a new drawing and draw it:
  landing in the decoy instead of on the keyboard tells them a YubiKey is set.
  Without one they learn nothing, since any drawing shows the keyboard.
- Without flash encryption, a read of the flash shows a drawing is stored. A
  device that keeps its seed words in flash or on SD and has no drawing of its
  own writes a randomly generated stand-in, at boot when its storage takes the
  write, so the presence of a drawing alone does not show the owner set one. A
  count of 1 or 6 to 12 strokes shows that someone enrolled it (a stand-in has
  2 to 5). A readable YubiKey record shows that a YubiKey was enrolled, until
  flash encryption is on.
- An update from a build with the old swipe erases the swipe and any stored
  drawing once, at its first boot, and shows a one time notice in whichever
  signer opens first: under the old rule a drawn word opened the decoy.

## Phase 1, flash and NVS encryption, secure boot in the same burn

**Status: in progress. Build profile complete, hardware acceptance not
started.** The staged plan, and why secure boot burns in the same first boot
rather than a later one, is in
[`specs/flash-encryption-secure-boot-rollout.md`](specs/flash-encryption-secure-boot-rollout.md).

`tools/build_encrypted_release.sh` produces flash encryption in RELEASE mode
plus NVS encryption. Plain flash encryption does not cover `nvs` data
partitions and the words live in NVS, so both are needed; the XTS keys go in an
`nvs_key` partition which is itself flash-encrypted.

The key size is XTS-AES-256. An earlier version of this page said AES-128 and
deferred the choice to the secure boot pass; that pass is this one, and no
board was ever burned at 128.

The same first boot enables secure boot v2. This recipe provisions the signed
bootloader before ordinary plaintext serial flashing is disabled; the SD
updater replaces apps, not the bootloader. There is no supported later
bootloader-provisioning step in this workflow. Phase 2 below says what that
means for who signs.

The first boot burns eFuses. It cannot be undone. Ordinary plaintext serial
flashing is disabled afterwards, but secure download mode still permits
flash writes and erases; see the rollback limits below. A separate rehearsal profile
(`KISS_ENC_REHEARSAL=1`) leaves reflashing available and carries no secure
boot, but still burns a flash encryption key permanently. Before either recipe
touches a board, `tools/check_efuse_fresh.py` reads its fuses: erasing flash
proves nothing about them.

What this changes per storage mode:

- **FLASH** goes from storing the words sealed under a key that sits beside
  them, which a flash dump opens, to storing both encrypted. This is the big
  one, and it is why FLASH on a beta device should be treated as a hot wallet.
- **SD CARD** already seals the words to a device key, so a lost card is
  inert either way. Encryption protects that device key at rest, which closes
  the case where someone holds the device *and* the card.
- **AMNESIC** is unaffected. Nothing is written anywhere.

### Secrecy is not integrity

Flash encryption is XTS-AES. It hides the bytes and says nothing about whether
they are the bytes we wrote. There is no tag, so an edited ciphertext block
decrypts to garbage rather than to a detected error. Confidentiality against a
flash dump is the whole of what it buys, and claiming more from it would be the
same overstatement as the scrub sentence below.

The SD path already goes further. `sd_seed_seal` in `main/kiss_seed_sd.c`
writes AES-CBC under one subkey and an HMAC-SHA256 tag over the header and the
ciphertext under a second, encrypt then MAC, compared in constant time. A card
whose file was altered fails to open and says which problem it hit, the
`W_SD_CORRUPT_B` screen.

The words in NVS now carry the same tag, from the same code: FLASH mode writes
a sealed blob in its own key domain (`keep_seal` in `main/kiss_seed.c`), and a
blob that fails its tag is reported as damaged rather than read as an empty
slot. Without it an owner whose flash was tampered with would see a wallet that
quietly does not derive, which looks identical to a bad write and to a
hardware fault.

On the beta the seal's key sits in the same unencrypted NVS partition as the
blob (F14 below). So the tag catches a bad write or a clumsy edit, but not an
attacker who can dump and rewrite flash, who can read the key, open the blob
and seal a new one. Sealing alone does not protect the words against a flash
dump; the burn in this phase is what does.

One consequence of the key choice is worth stating here rather than leaving it
to be discovered. The device key is random, minted once and held in NVS. It is
not derived from the seed and cannot reproduce it. So a sealed card opens on
exactly one device, and knowing the recovery words does not open it. There is no
decrypt tool and there is deliberately not going to be one; the card is not a
backup, paper is, and `G_STORAGE_CONFIRM_SD_B` says so before the move happens.

**Moving FLASH to SD CARD does not scrub the old words on a beta device.** The
screen says the old copy was removed, and the NVS entry is indeed deleted, but
NVS is log structured: deletion is logical, and the bytes stay on their flash
page until a compaction that may never come. On a beta board that page is
plaintext, so a flash dump can still recover a wallet that was moved to a card
specifically to get it off flash. Once this phase lands the residue is
ciphertext and the sentence on screen becomes true as written.

The obvious fix, erasing the whole NVS partition on the move, is deliberately
not taken. The SD device key lives in that partition, and a power cut between
the erase and its restore would leave a card no device can open. That trade is
recorded at `main/kiss_seed.c`'s `storage_publish_sd`. The durable fix is the
eFuse backed device key, which removes the key from the set that has to survive
an erase; until then the honest statement is this paragraph rather than a
migration that can lose a wallet.

That key has to be decided before a board is burned, not after. The secure
boot burn locks eFuse read protection for good (it burns `WR_DIS_RD_DIS`), and
an eFuse device key is only worth having if it is read protected, so a board
burned with today's recipe can never gain one. On such a board the residue is
ciphertext anyway; what it keeps is the power cut trade above.

All three modes are offered on every build. SD was previously gated behind
encryption, which was backwards: it withheld the safer persistent mode while
shipping FLASH in the clear on the same firmware.

Testing in progress on a disposable device: the migrations between all three
modes, missing card boot, interrupted writes, wipe with the card absent, corrupt
files, and a flash dump check. See
[`specs/sd-seed-storage.md`](specs/sd-seed-storage.md).

## Rollback protection

**Status: mostly free with phase 1, plus one cheap addition worth making.**

Worth being precise here, because the usual answer is misleading.

**On an encrypted final device, signed SD updates remain the supported update path.**
Flash encryption in RELEASE mode ends ordinary reflashing over the cable: a
new image written that way is plaintext, and the board cannot run it. The
cable can still overwrite or erase flash, and a copy of this board's own
earlier flash, taken while it was encrypted, can boot again if restored at the
same offsets, as long as its signature and security version are still accepted.
Obtaining that ciphertext requires a separate readout, such as a physical flash
backup; secure download mode does not provide it. What it
does not close is the SD updater, which deliberately offers OLDER signed
images behind a warning (`WFW_ERR_OLDER` in `main/kiss_fw.h` -- a silent
refusal that falls back to an old image would be worse than an offer the owner
can read). An SD downgrade within the accepted security version is therefore
gated by the owner's judgement. Raising the eFuse security version rejects
older security versions through either path; it does not prevent replay of
ciphertext whose signature and security version remain accepted. The visibility
work below covers the supported SD update flow.

**On a normal beta device, no counter would help yet.** ESP-IDF's anti rollback
feature stores a security version in eFuse and has the bootloader refuse older
images. Without secure boot the bootloader itself can be replaced, so the check
is bypassed by the same person it is meant to stop. Shipping it before phase 2
would add a config flag and no security.

(This paragraph used to end "and KISS has no OTA: firmware only ever arrives
over USB serial, deliberately." That stopped being true when the SD update path
landed. Firmware now arrives two ways: the cable, and a signed image on a card
checked against the key in the running app. The argument above is unaffected --
without secure boot the bootloader can still be replaced, so an eFuse version
counter still stops nobody -- but the reason is the bootloader, not the absence
of an update path.)

**What is worth doing: make a downgrade visible.** Record the highest firmware
version this device has ever run in NVS. On boot, if the running version is
lower, say so on the home screen in plain words, next to the fingerprint. It
does not prevent anything, and it should not claim to. It turns a silent
downgrade into something the owner sees, which is the same bargain the signing
screen already makes with fee and dust cautions: show it, explain it, let the
person decide.

Cost is small: one NVS key, a comparison at boot, one banner and one explainer
card in the existing `?` vocabulary. It survives a wipe deliberately, since the
point is to track the device, not the wallet.

## Phase 2, secure boot v2

**Status: in the release recipe, burned in the same first boot as phase 1.
Hardware acceptance not started.**

Secure boot v2 cryptographically binds the device to firmware signed by a
known key, so a modified image will not boot.

Until a board is burned, state the gap plainly: **an attacker with prolonged
physical access to an unencrypted device can flash modified firmware, and the
interface will look identical.** Reproducible builds and signed release hashes
let you verify what *you* install. They cannot stop someone else installing
something different later.

The design question this section used to leave open is settled, and the
answer decides who the signer is for: **the key is the builder's.** Whoever
runs the encrypted recipe mints their own three RSA-3072 keys, the board
trusts those and nothing else, and its updates from then on are that
builder's own signed output. A project key would have made a device that runs
only official firmware, which is stronger against tampering and wrong for a
DIY signer whose owners are meant to build and flash their own. Three keys
because the chip holds three digests and revokes any slot left empty on first
boot, so a leaked key can be rotated out by the next one, where one key never
could be. The scheme is RSA-3072 rather than the secp256r1 key the SD update
lane publishes, because ECDSA secure boot is errata'd on this chip.

**Planned: keys from your own seed.** An owner should be able to lock a board
to keys derived from their own seed with BIP85, so there is no key file to
store or lose and nobody else's key, ours included, can ever sign for that
board. The seed backup already covers these keys. The device signs an image
only after the owner has checked its hash against a reproducible build.
Losing the seed means the board can never update again, which is acceptable
only because losing it already means losing the funds. Release signing stays
on the project's hardware key. This waits for ShieldSigner and Kern to finish
their seed-derived secure boot work, so we can build on what they learn.

## Accepted risks

Four findings from the internal audit that will not be fixed as written. Two
wait on the flash and secure boot burn above; two are properties the design
chose on purpose. They are recorded here so a reader can weigh them, and so
nobody rediscovers them as new.

### Erased seed words stay in flash (F3)

Changing storage mode migrates the words, verifies the new copy, then erases
the old one with `nvs_erase_key`. That is a logical delete: the entry is marked
dead and the bytes stay in the partition until the page is compacted. The
partition is plaintext on the beta lane, so a flash dump still recovers words
that were supposedly removed.

The STORAGE CHANGED screen says exactly that rather than claiming the old copy
is gone. Closing this needs flash encryption on the shipping lane, at which
point the screen's wording should be revisited too.

### Sealed words and their key share one partition (F14)

The words are no longer stored as a cleartext string. They live in a sealed
blob encrypted under a key, and both sit in the same plaintext NVS partition,
so a dump reads the blob and the key that opens it. Moving the key to another
partition protected by the same absent encryption would buy nothing.

Stated plainly: against an attacker who can dump flash, the beta protects the
words by obscurity of format, not by cryptography. The passphrase is what
stands between a dump and the coins.

### Without a passphrase, KISS is the front door

On a device with no passphrase the decoy is the only signer, so KISS opens the
funded keys straight from the game, with no login screen. There is no drawing
step then: setup asks for one only after a passphrase is chosen. Matching is
geometric, so timing tells an attacker nothing, and the drawing is replayable
by anyone who watched it once. There is deliberately no attempt counter and no
failure message, because either would prove a second way in exists. An owner
who wants their coins behind more than the game sets a passphrase.

### Firmware signing without secure boot resists a card, not a cable (F16)

SD update verifies signatures for real. An image that does not verify is
refused, the running slot survives a rejection, and a build with no signing key
refuses updates outright rather than waving them through. That stops an
attacker who hands you a card. It does nothing against one who can write flash
directly, because without secure boot the bootloader runs whatever is in the
slot, and the verification key comes from the running app's own signature
block, which is circular once that app is replaced.

The encrypted release recipe closes the cable side of this: secure boot v2
and XTS-AES-256 flash encryption burn in the same first boot (phases 1 and 2
above). No board has been burned with it yet, so on every device in use today
this finding stands as written.

## External review

**Status: not scheduled.**

Nobody outside the project has reviewed the signing path, the PSBT parser or
the BIP39 and BIP352 implementations. Until that happens, "verified on device"
means verified by code that has been read by its author and its tests.

Those tests are not nothing. `sim/build_test.sh` covers BIP39 vectors, the PSBT
parser under ASAN and UBSAN fuzzing, the full BIP352 and BIP374 vector sets, and
BIP376 spend signatures cross-checked against an independent implementation. But
a passing test suite tells you the code does what its author expected, which is
a different question from whether what they expected is safe.

## What already holds

Not phases, shipped properties:

- **No radio, enforced at build time.** The release build fails to link if any
  radio or networking code is present.
- **Reproducible builds.** CI rebuilds each release; local hashes must match.
- **GPG signed release hashes**, fingerprint
  `166A CBF3 7786 FCEA A694 96DE 886F 1BFE B84E F1C0`. Cross check it from more
  than one source, since a fingerprint published only here is only as
  trustworthy as this page.
- **Every output re-derived on the device** before a signature is possible.
- **Three entropy sources at wallet creation**, the camera, the chip's hardware
  RNG, and the timing of the user's own taps, hashed together so that no single
  one decides the words. The taps are a source no manufacturer can reproduce.
- **The installer cannot serve a stale binary.** CI fails if the page offers a
  build whose version does not match `VERSION`.
- **Vendored dependencies**, pinned. See
  [`../THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md).

## Signing is verifiable

Dark Skippy is a signing-time attack: malicious firmware chooses the nonce of a
signature so that it leaks bits of the master seed, and an attacker reads them
back off the blockchain across two signatures. A perfectly generated seed is
exfiltrated anyway, because the leak is in the nonce, not the seed. The three
entropy sources above do not address it. Independent verification of actual
signing output is needed to detect malicious nonce selection.

KISS's software signing paths use fixed nonce rules. This makes their output
independently reproducible, but malicious firmware can replace those rules and
bypass the self-tests. Determinism in published source is not proof that an
installed device followed it on a real transaction.

**The frozen rules.** Stated so an independent implementation reproduces every
KISS signature from the seed:

- **ECDSA** (legacy, nested, native inputs): RFC6979 deterministic nonce with
  low-R grinding, the counter incremented until R is low. This is
  `EC_FLAG_GRIND_R` and it matches Bitcoin Core, so a Core signer with the same
  key produces the same bytes. KISS refuses any sighash that is not ALL or
  DEFAULT, so the message is unambiguous.
- **Schnorr** (silent-payment spends, the only Schnorr path): plain BIP340 with
  `aux_rand` all zero, the standard deterministic nonce. Nothing about it is
  KISS-specific, so any conforming BIP340 signer holding the same key produces
  the same bytes. `sp_schnorr_sign` takes no aux argument at all: there is no
  call site at which a nonce input could be chosen.

**Pinned in CI.** `sim/sign_vectors.h` holds the exact signature bytes for the
ECDSA cases (computed independently with embit,
`tools/sign_fixtures/gen_sign_vectors.py`) and the silent-payment Schnorr spends
(computed with the BIP340 reference signer,
`tools/sign_fixtures/gen_sp_sign_vectors.py`), never copied from KISS's own
output. The test suite asserts them, so any drift in nonce derivation fails the
build. A determinism check signs the same PSBT twice and requires identical
bytes. The device re-signs two of the vectors at boot on its own field
arithmetic, and a unit that cannot reproduce them signs nothing at all.

**Checking a unit yourself.** Sign the same PSBT, with the same seed, on a
second signer you trust independently: a second KISS you compiled yourself from
audited source, Bitcoin Core for the ECDSA inputs, or any stock BIP340 signer
for the taproot ones -- the rules above are the standard ones, so the second
signer must use exactly the same deterministic rules. Compare the actual
exported signatures on a trusted computer before broadcast, using
`tools/compare_psbt_signatures.py` with the original unsigned PSBT and both
unfinalized exports. A mismatch requires investigation and is not itself proof
of malice. The device's displayed `SIGNATURE` code is not sufficient: malicious
firmware can display the expected code while exporting different bytes.

**What self-tests do not do is stop malice.** Firmware willing to choose a
leaking nonce can delete the boot selftest and print whatever code it likes.
Secure boot on a provisioned device restricts firmware authorization, not the
behavior of authorized firmware or code compromised at runtime. The normal
beta lane does not enable it. Determinism makes nonce deviations checkable, and
the check is the comparison above -- whose entire strength is the independence
of the second signer. Two units running the same untrusted build prove nothing:
they leak identically and still match.
See [`specs/verifiable-determinism.md`](specs/verifiable-determinism.md).

## Reporting

Security issues: open a GitHub issue for anything already public, or contact
the maintainer directly for anything that is not. There is no bug bounty.
