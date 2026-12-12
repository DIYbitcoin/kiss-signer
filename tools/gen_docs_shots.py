#!/usr/bin/env python3
"""Turn simulator frames into the documentation screenshots.

Every picture in docs/shots/ is a real frame the simulator rendered, not a
photo of a screen and not something exported by hand. That matters twice over:

  * a hand-captured screenshot goes stale the moment a layout moves, and
    nobody notices until someone follows a guide that no longer matches the
    firmware;
  * the walkthrough doubles as a review surface. If a frame in here looks
    wrong, the screen IS wrong.

SECTIONS below is the single source for both the images and the prose, so
docs/walkthrough.md cannot drift from what the pictures actually show.

Usage:
    bash tools/gen_docs_shots.sh          # build sim, run it, write everything
    python3 tools/gen_docs_shots.py       # frames already in /tmp
    python3 tools/gen_docs_shots.py --check   # manifest and pages, needs no frames
    python3 tools/gen_docs_shots.py --fresh [axis]   # pictures vs the walk's frames

--check needs no simulator: it catches a save() renamed or deleted out from
under the manifest, and a generated page edited by hand. --fresh runs after a
walk and fails when a committed picture is not what that walk drew. It compares
decoded pixels, never files, because two zlib versions can encode the same
image to different bytes. The reveal GIF is not compared: it is built from the
game menu and the home screen, and both of those pictures are.

PNG is written here rather than with Pillow on purpose: the frames are plain
8-bit RGB, the encoder that needs is thirty lines, and CI plus a fresh clone
then need no image library at all.
"""

import os
import re
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# The frames are wherever the walk that made them put them: KISS_SIM_TMP,
# unset it is /tmp, exactly as before (main/kiss_simpath.h). The regexes below
# read save() literals out of the SOURCE, which still say "/tmp/..." because
# that is what the code says -- only the run-time destination moves.
SRC = os.environ.get("KISS_SIM_TMP") or "/tmp"
OUT = os.path.join(ROOT, "docs", "shots")
MD = os.path.join(ROOT, "docs", "walkthrough.md")
SIM = os.path.join(ROOT, "sim", "sim_main.c")
REVIEW = os.path.join(ROOT, "docs", "review")

# (heading, intro, [(output name, sim frame, caption)])
SECTIONS = [
    ("Returning from Fruit Island",
     "The signer has no icon and no launcher. You get back to it by drawing "
     "the letters K, I, S, S on the game menu with a fingertip. Nothing on "
     "the screen invites you to, and a wrong gesture does nothing at all.",
     [
         ("01-island-menu", "sim_menu_back",
          "This is everything an onlooker sees: a fruit game. No button for "
          "it, no lock icon, no hint that anything else is installed."),
         ("02-kiss-login", "sim_login",
          "Draw your own drawing anywhere on the menu and the passphrase login "
          "opens. K, I, S, S opens the spare signer instead, with no login."),
         # Rules 1 and 2 are stated at the top of the page now, so this
         # caption states them once more only where they turn into something
         # to DO: write the code on the paper you already have.
         ("03-signer-home", "sim_home",
          "Your recovery words and your exact passphrase together make these "
          "keys, and the fingerprint here is what those keys are called.\n\n"
          "Write it down once, on the same piece of paper as your recovery "
          "words: the eight character code on this screen. If the code here "
          "ever differs from your paper, you typed the passphrase wrong. "
          "Lock and try again."),
     ]),

    ("Choosing where the recovery words are kept",
     "Storage is chosen while keys are created or restored, and it can be "
     "changed later from an unlocked signer. All three modes are offered on "
     "every build; the passphrase, never stored here, is what guards your real "
     "keys whichever mode holds them.",
     [
         ("03a-setup-storage", "sim_setup_storage",
          "Setup asks what remains after you power off, before the recovery "
          "words are committed. FLASH keeps the seed words on this device (they "
          "open the decoy if it is taken); AMNESIC keeps nothing; SD CARD seals "
          "the seed words to a card only this signer can open."),
         # sim_storage_pop was the popover 5482bc7 removed ("nothing floats
         # over the page"); the caption below was rewritten for the inline row
         # that replaced it and the frame name was left behind, so the shot has
         # been unbuildable since. sim_storage_choose IS that screen.
         ("03b-settings-storage", "sim_storage_choose",
          "SETTINGS → BACKUP states the current mode on the row and opens this "
          "to change it: three modes, each saying where the seed words end up, "
          "with "
          "the one in force ticked. Moving between them still requires a "
          "deliberate slide and verifies the destination before removing the "
          "source."),
         # SETTINGS itself, which the walkthrough sent people to twice without
         # ever showing. The simulator has captured this frame all along.
         ("03c-settings", "sim_settings",
          "SETTINGS itself, the page both of those are reached from. Five "
          "section groups, one on screen at a time; every row states its "
          "current value beside its name, so nothing here has to be opened to "
          "be checked."),
     ]),

    # Kept before pairing/receiving/signing: those are done from whichever
    # signer the drawing opened.
    ("Two ways in: the spare signer",
     "A passphrase field on screen is itself a tell. It proves there is "
     "something to leave out of it, and you can never show that the "
     "passphrase you gave was the last one. So the obvious gesture opens a "
     "real, working signer that asks for nothing, and the passphrase lives "
     "behind a drawing of your own.",
     [
         ("02a-duress-intro", "sim_duress_intro",
          "Drawing KISS on its own opens a spare signer: the same recovery "
          "words with no passphrase. It has its own fingerprint, pairs with a "
          "coordinator and signs, because a signer that cannot do those "
          "things is not a story anyone would believe."),
         ("02b-duress-fund", "sim_duress_fund",
          "Put a small amount in it. An empty signer looks exactly like one "
          "with something hidden behind it."),
         ("02c-word-write", "sim_word_setup",
          "Then draw your own with your finger, twice, before anything "
          "is saved: 1337, initials, a shape, anything you can draw the same "
          "way again. Drawn on the menu, it asks for your passphrase, and the "
          "passphrase opens your real signer. Nobody else knows what to draw."),
         ("02d-word-refuse", "sim_word_refuse_kiss",
          "A drawing that reads as KISS is refused, so the two can never be "
          "mistaken for each other. Forgot yours? Draw KISS and draw a "
          "new one in SETTINGS, SECURITY, WAYS IN."),
     ]),

    ("Pairing with Sparrow",
     "Pairing hands Sparrow a watch-only map of your keys so it can find "
     "your addresses and build transactions. It never hands over anything "
     "that can spend.",
     [
         ("04-keys-facts", "sim_winfo_coord",
          "KEYS is one page about one thing: how a coordinator comes to "
          "watch these keys. PAIRING shows it the QR, SCAN KEY hands a "
          "silent payments coordinator the key that finds payments without "
          "being able to spend them, and FIRST ADDRESS is how you check the "
          "pairing landed on the right keys. The [ ? ] mark explains the "
          "page."),
         ("05-pair-sparrow", "sim_pair",
          "PAIR COORDINATOR with Sparrow selected shows the descriptor "
          "Sparrow reads. Scan it with Sparrow's webcam, or export to SD. "
          "Tap the + beside any QR to enlarge it."),
         ("06-pair-explained", "sim_pair_help",
          "The \"?\" spells out what the coordinator can and cannot do with "
          "what you just handed it."),
     ]),

    ("Verifying the first receive address",
     "Do this once, before any money moves. It is the step that catches a "
     "computer showing you an address that is not yours.",
     [
         ("07-receive", "sim_recv",
          "RECEIVE opens on the freshest address KISS derived on the "
          "device: its QR, the eight characters to compare, and whether "
          "this signer has handed it out before. Read it here, on the "
          "device, never off the computer."),
         ("08-verify-match", "sim_vfy_yes",
          "VERIFY re-derives whatever address you type in. Green means KISS "
          "found it in these keys, independently of whatever displayed it."),
         ("09-verify-wrong-net", "sim_vfy_wrong_net",
          "A well-formed address from the wrong network fails red. So does "
          "an address that is simply not one of yours."),
     ]),

    # Before the tiny real payment, the rehearsal that costs nothing. This is
    # where the practice run belongs: it was proposed as a row in the home
    # trail, and a signer that nags about a rehearsal is a signer teaching
    # from the one place an owner cannot skip.
    ("Practising on testnet first",
     "Testnet coins are free and buy nothing, so the whole loop can be "
     "rehearsed with nothing at stake. SETTINGS > SIGNER switches the "
     "network, and the same seed words open a separate set of keys there.",
     [
         ("09a-home-testnet", "sim_home_testnet",
          "The chip beside the title says TESTNET for as long as the signer "
          "is on it, and every address it hands out starts tb1. Point your "
          "coordinator at the same network, fill it from a testnet faucet, "
          "then run the loop you will run for real: verify an address, "
          "receive, sign, broadcast. Switch back the same way afterwards and "
          "check the chip is gone before anything real arrives."),
     ]),

    ("Receiving a tiny test payment",
     "Send yourself an amount you would not mind losing, and confirm it "
     "arrives, before your keys hold anything real.",
     [
         ("10-receive-first", "sim_recv1",
          "NEXT ADDRESS steps to the next one this signer has not handed "
          "out. Tap ADDRESS #N to step back through the recent ones, or the "
          "QR for a full-screen scan view."),
         ("11-receive-reuse", "sim_recv_used",
          "The lamp reads UNUSED until this signer has handed the address "
          "out. On one it has, it turns amber and says to take the next: "
          "reusing an address links the payments in public."),
     ]),

    # The order of these five is the safety argument: see what you are
    # agreeing to, then hold, then carry the signature back yourself.
    ("Signing and broadcasting a tiny transaction",
     "Sparrow builds the transaction and Sparrow sends it. KISS only signs, "
     "and it is never online to broadcast anything itself.",
     [
         ("12-sign-choose", "sim_sign_files",
          "Signing always starts from an unsigned transaction Sparrow made, "
          "over SD card or QR. KISS never builds one itself."),
         ("13-sign-verify", "sim_sign_verify",
          "What you are actually agreeing to: who gets paid, the network fee, "
          "and the total leaving your keys. Money coming back to you is "
          "labelled change only when KISS re-derived that address itself."),
         ("14-sign-slide", "sim_sign_hold",
          "Signing takes a deliberate slide, not a tap, so no single stray "
          "touch can ever sign anything."),
         ("15-sign-done", "sim_sign_done",
          "Signed. The signed file or QR has to go back to Sparrow, and "
          "Sparrow broadcasts it. Nothing has been sent yet at this point."),
         ("16-sign-qr-out", "sim_qr_out1",
          "Handing the signature back by animated QR when there is no SD "
          "card. Point Sparrow's webcam at it and let it run; tap the QR if "
          "the camera needs larger modules."),
     ]),

    # The two screens that answer "should I trust this box", and the two the
    # walkthrough never showed. They are reachable from SETTINGS on either
    # SECURITY or BACKUP; the page names whichever tab you came from.
    ("Checking the signer itself",
     "Two questions you can ask this device about its own keys, at any time, "
     "with nothing leaving it. SETTINGS > SECURITY > AUDIT.",
     [
         ("17-audit", "sim_audit_choose",
          "HOW YOUR KEYS WERE MADE reads back the source this signer "
          "recorded when the seed words were made: dice, coin flips, the camera "
          "and "
          "your taps, a blind draw, or brought in from somewhere else. It is "
          "the one fact about a set of keys you cannot recover by looking at "
          "the seed words."),
         ("18-audit-randomness", "sim_rng_result",
          "ENTROPY AUDIT takes 5000 numbers from the chip and counts them "
          "into 100 groups. An even spread inside the fair range is what a "
          "working chip looks like; it cannot prove the chip is honest, "
          "because good software passes the same test, and the screen says "
          "so. A fair chip fails this about 1 run in 500, so run it again "
          "before worrying."),
     ]),
]


# The pictures README.md and docs/guide.html already used. They were captured
# by hand, which is why several of them drifted a release behind the firmware.
# Mapping them here puts them on the same footing as the walkthrough: one
# command regenerates every screenshot in the repo. The frame chosen for each
# is the one matching the alt text already written at the call site.
# The three unreviewed axes from design_handoff_kiss_signer/ADDENDUM-03. After
# this table exists, `bash tools/gen_docs_shots.sh` writes each set under
# docs/review/<axis>/ so theme, network and CJK regressions can be looked at by
# a person or diffed by CI instead of argued about in prose.
#
# env    what sim run this axis needs, empty when the canonical run captured it
# pfx    the frame prefix save() adds, from SIM_LANG in sim_main.c
# extra  (output name, frame) pairs no canonical target already covers
AXES = {
    "green": dict(
        env={"SIM_ACCENT": "GREEN"}, pfx="", extra=[],
        note="GREEN accent, English, mainnet. ADDENDUM-02's axis, the one "
             "MONO hides because MONO's accent is ink."),
    "testnet": dict(
        env={}, pfx="",
        # sim_net_choose was the network DROPDOWN, and there is no dropdown
        # any more -- 5482bc7 made five settings rows resolve their own pick in
        # place. The frame it left behind is the row itself on its first
        # testnet value, and this reference kept naming the dead one, so every
        # release since has died here before it built anything.
        extra=[("t0-network", "sim_settings_tn_first"),
               ("t0a-signet-settings", "sim_settings_signet"),
               ("t0b-signet-home", "sim_home_signet"),
               ("t1-home", "sim_home_testnet"),
               ("t2-settings", "sim_settings_tn"),
               ("t3-receive", "sim_recv_tn"),
               ("t4-receive-detail", "sim_recv_detail_tn"),
               ("t5-receive-sp", "sim_recv_sp_tn"),
               ("t6-verify", "sim_verify_tn")],
        note="The test networks, MONO, English. The walk already captures "
             "these near the end and they were published nowhere. SIGNET is a "
             "label: the same keys, the same tb1 addresses, a different chain."),
    "ja": dict(
        env={"SIM_LANG": "ja"}, pfx="ja", extra=[],
        # PARKED, and the reason is a rule this project already wrote down.
        # English is the only locale that moves while the UI is still moving,
        # so the other twenty carry wording that is going to be thrown away and
        # the walk's needles are English strings those screens do not hold. Six
        # of them fail here today and every one is that, not a device fault.
        #
        # This axis nevertheless GATED THE RELEASE, because gen_docs_shots.sh
        # exits on any axis that fails. So the English-only rule and the release
        # script disagreed, and the script won: no release could be cut at all.
        # It is skipped until the translation sweep, and it says so rather than
        # disappearing quietly.
        #
        # DOCS_SHOTS_ALL_AXES=1 runs it anyway, which is what the sweep will do.
        parked="translations are one sweep AFTER the UI stops moving; the "
               "walk's needles are English strings this locale has not been "
               "given yet",
        note="Japanese. Every title and primary button drops from wt_font34 "
             "to wt_font28, since the 34 rung has no CJK face by design."),
}


def live_axes():
    """Axis names the release actually renders. See the ja entry above."""
    if os.environ.get("DOCS_SHOTS_ALL_AXES"):
        return list(AXES)
    return [a for a in AXES if not AXES[a].get("parked")]


LEGACY = [
    ("docs/readme/menu.png",              "sim_menu"),
    ("docs/readme/signer-home.png",            "sim_home"),
    ("docs/readme/setup-1-choose.png",    "sim_setup_choose"),
    ("docs/readme/setup-2-words.png",     "sim_setup_words"),
    ("docs/readme/setup-3-quiz.png",      "sim_setup_quiz"),
    ("docs/readme/setup-4-passphrase.png", "sim_setup_pass"),
    ("docs/readme/verify-backup.png",     "sim_verify_ok"),
    ("docs/readme/use-1-receive.png",     "sim_recv"),
    ("docs/readme/use-2-sign.png",        "sim_sign_verify"),
    ("docs/readme/use-3-qr.png",          "sim_qr_out1"),
    ("docs/readme/use-4-sd.png",          "sim_sign_done"),
    ("docs/readme/warn-caution.png",      "sim_sign_combo"),
    # sim_home_fp, not sim_winfo_help: the KEYS screen's "?" chips moved down
    # when that column was re-laid out, so the scripted tap behind
    # sim_winfo_help now misses the chip and saves the unchanged screen. This
    # is the same explainer, reached from the home fingerprint chip instead.
    ("docs/readme/learn-card.png",        "sim_home_fp"),
    ("docs/media/game-menu.png",          "sim_menu"),
    ("docs/media/signer-home.png",        "sim_home"),
    ("docs/media/passphrase-warning.png", "sim_setup_warn"),
    ("docs/media/export-descriptor.png",  "sim_pair"),
    ("docs/media/sign-verify.png",        "sim_sign_verify"),
    ("docs/media/qr-scan.png",            "sim_qr_scan"),
    ("docs/media/audit-randomness.png",   "sim_rng_result"),
    ("docs/media/setup-storage.png",      "sim_setup_storage"),
]


def shots():
    for _, _, items in SECTIONS:
        for it in items:
            yield it


def targets():
    """(absolute output path, frame) for everything this script writes."""
    for name, frame, _ in shots():
        yield os.path.join(OUT, name + ".png"), frame
    for rel, frame in LEGACY:
        yield os.path.join(ROOT, rel), frame


def review_targets(axis):
    """(output path, frame) for one axis: the walkthrough set plus its extras.

    Frame names get the SIM_LANG prefix save() adds, so this is what actually
    landed in /tmp after the axis's sim run. `extras` are frames no canonical
    target covers, so testnet does not have to invent duplicate save() calls.
    """
    a = AXES[axis]
    pre = ("sim_%s_" % a["pfx"]) if a["pfx"] else "sim_"

    def px(frame):
        return pre + frame[4:] if frame.startswith("sim_") else frame

    for name, frame, _ in shots():
        yield os.path.join(REVIEW, axis, name + ".png"), px(frame)
    for name, frame in a["extra"]:
        yield os.path.join(REVIEW, axis, name + ".png"), px(frame)


def write_review(axis):
    """One axis set. No GIF, no captions: both belong to the canonical set."""
    want = list(review_targets(axis))
    missing = [f for _, f in want
               if not os.path.exists(os.path.join(SRC, f + ".ppm"))]
    if missing:
        sys.stderr.write("axis %s has no frame for: %s\n"
                         % (axis, ", ".join(sorted(set(missing)))))
        return 1
    total = 0
    for path, frame in want:
        w, h, px = read_ppm(os.path.join(SRC, frame + ".ppm"))
        if (w, h) != (800, 480):
            sys.stderr.write("%s: want 800x480, got %dx%d\n" % (frame, w, h))
            return 1
        os.makedirs(os.path.dirname(path), exist_ok=True)
        total += write_png(path, w, h, px)
    print("docs/review/%-10s <- %2d frames, %5.0f KB"
          % (axis, len(want), total / 1024.0))
    return 0


def review_index_text():
    """One page per axis, pictures only. Captions stay in walkthrough.md so
    a reviewer reads one description of each screen, not four that can
    disagree."""
    out = ["<!-- Generated by tools/gen_docs_shots.py. Do not edit by hand. -->",
           "", "# Review sets", "",
           "The walkthrough renders in one state: MONO, English, mainnet, "
           "funded. These are the same screens under the conditions nothing "
           "has been reviewed against yet. What each screen is for is written "
           # ../, because this page is written into docs/review/ and the
           # walkthrough sits one level up in docs/. It said "walkthrough.md"
           # and somebody corrected the OUTPUT by hand; the next render put
           # the break straight back, which is what generated files do to a
           # hand fix. The link belongs here, where it is written.
           "once, in [the walkthrough](../walkthrough.md).", ""]
    for axis in AXES:
        out += ["## " + axis, "", AXES[axis]["note"], ""]
        if axis not in live_axes():
            # Named, not dropped. An axis that vanishes from this page reads as
            # an axis nobody thought was worth reviewing.
            out += ["**Not rendered:** " + AXES[axis]["parked"] + ".", ""]
            continue
        for path, frame in review_targets(axis):
            name = os.path.basename(path)[:-4]
            out += ["![%s, %s](%s/%s.png)" % (axis, name.replace("-", " "),
                                              axis, name), "",
                    "`%s`" % frame, ""]
    out += ["---", "", "Regenerate with `bash tools/gen_docs_shots.sh`.", ""]
    return "\n".join(out)


def write_review_index():
    p = os.path.join(REVIEW, "index.md")
    os.makedirs(REVIEW, exist_ok=True)
    text = review_index_text()
    with open(p, "w") as fh:
        fh.write(text)
    print("%d lines -> %s" % (len(text.split("\n")), os.path.relpath(p, ROOT)))
    return 0


def read_ppm(path):
    """Parse a binary P6 PPM. Returns (w, h, rgb_bytes)."""
    with open(path, "rb") as fh:
        data = fh.read()

    fields, i = [], 0
    while len(fields) < 4:                       # P6, width, height, maxval
        while i < len(data) and data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":                # comments run to end of line
            while i < len(data) and data[i:i + 1] != b"\n":
                i += 1
            continue
        j = i
        while j < len(data) and not data[j:j + 1].isspace():
            j += 1
        fields.append(data[i:j])
        i = j
    i += 1                                       # exactly one space after maxval

    if fields[0] != b"P6":
        raise ValueError("%s: not a binary PPM (got %r)" % (path, fields[0]))
    w, h, maxval = int(fields[1]), int(fields[2]), int(fields[3])
    if maxval != 255:
        raise ValueError("%s: want 8-bit samples, got maxval %d" % (path, maxval))

    px = data[i:i + w * h * 3]
    if len(px) != w * h * 3:
        raise ValueError("%s: truncated, want %d pixel bytes got %d"
                         % (path, w * h * 3, len(px)))
    return w, h, px


def write_png(path, w, h, rgb):
    """Minimal 8-bit truecolour PNG. No palette, no interlace, filter 0."""
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)                            # filter type 0 per scanline
        raw += rgb[y * stride:(y + 1) * stride]

    def chunk(tag, payload):
        return (struct.pack(">I", len(payload)) + tag + payload
                + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF))

    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
           + chunk(b"IEND", b""))
    with open(path, "wb") as fh:
        fh.write(png)
    return len(png)


# ---------------------------------------------------------------- the reveal

# The one thing in this repo a screenshot cannot show: the game becoming a
# signer. README.md described it in prose between a picture of the start and a
# picture of the end, with the whole pitch missing from the middle.
#
# Recording it turned up why nobody had done it. The device draws NOTHING while
# the gesture is made: the menu idles, its stars twinkle, and 56 frames later
# the signer is simply there. That is the security property doing its job, and
# it is also a jump cut that teaches nobody where to draw.
#
# So the frames are real and the finger is drawn on: sim/sim_main.c writes the
# touch coordinate beside every frame it captures, and the stroke is traced from
# that file. Tracing from the data rather than from a copy of the stroke table
# means the annotation cannot drift the first time a coordinate moves. The
# README caption says the trace is added, because a reader who expected the
# device to draw it would be looking for a trail that is not there.
REVEAL_FRAMES = os.path.join(SRC, "sim_reveal_%03d.ppm")
REVEAL_PATH = os.path.join(SRC, "sim_reveal_path.txt")
REVEAL_GIF = os.path.join(ROOT, "docs", "media", "kiss-reveal.gif")

# Two frames per GIF frame: the walk runs at LVGL's 16ms tick, so 32ms is real
# time, and 6 centiseconds is the closest a GIF can express it. Under 20ms some
# browsers silently clamp to 100, which would play the gesture five times slower
# than a hand makes it.
REVEAL_STEP = 2
# The signer's opening is sampled thinner than the gesture. The gesture is the
# part being taught and every frame of it is a hand moving; the opening is one
# long ease, and at every third frame it reads identically for two thirds of
# the bytes.
REVEAL_TAIL_STEP = 3
REVEAL_DELAY = 6
# The beat at the end. It was TWO SECONDS against a 2.16s drawing, which does
# not read as a pause, it reads as broken -- reported from the bench as
# "stalling and seemingly pausing after the KISS swipe". It came down to 0.9s,
# and the loop has since grown by the signer's own opening, so 1.2s is under a
# quarter of it again and holds long enough to read the fingerprint.
REVEAL_HOLD = 120                                # the beat on the signer

# What counts as a screen that has stopped moving: the menu grid twinkles
# behind the signer forever, so "still" is a couple of sampled bytes and never
# zero.
REVEAL_STILL = 3
# ...and stillness alone does not mean finished. The signer's opening rests for
# ten frames between the scramble and the flight into the pill, so the first
# quiet stretch is an intermission, and stopping at it held the loop on a
# fingerprint hanging in mid screen with its pill still empty. The end is found
# from the BACK instead: the last recorded frame of this screen, walked
# backwards past whatever it was already holding.
REVEAL_TAIL_MIN = 4


def theme_colour(name):
    """A hex colour from main/kiss_theme.h. Never invent one, never copy one.

    A colour the 3.5in overrides is written KISS_NARROW ? narrow : wide, and
    these frames are the 4.3in's, so the wide value is the one they drew."""
    with open(os.path.join(ROOT, "main", "kiss_theme.h")) as fh:
        m = re.search(r"#define\s+%s\s+lv_color_hex\("
                      r"(?:KISS_NARROW\s*\?\s*0x[0-9A-Fa-f]{6}\s*:\s*)?"
                      r"0x([0-9A-Fa-f]{6})\)" % name, fh.read())
    if not m:
        raise ValueError("no %s in main/kiss_theme.h" % name)
    v = int(m.group(1), 16)
    return (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF


def disc(px, w, h, cx, cy, r, rgb):
    """Filled circle, clipped to the frame. The pen this traces strokes with."""
    for y in range(max(0, cy - r), min(h, cy + r + 1)):
        dy = y - cy
        for x in range(max(0, cx - r), min(w, cx + r + 1)):
            dx = x - cx
            if dx * dx + dy * dy <= r * r:
                i = (y * w + x) * 3
                px[i], px[i + 1], px[i + 2] = rgb


def segment(px, w, h, a, b, r, rgb):
    """A round-capped line, drawn as discs along it. Short strokes, so the
    cost of not being clever is a few thousand pixels."""
    (x0, y0), (x1, y1) = a, b
    steps = max(abs(x1 - x0), abs(y1 - y0), 1)
    for s in range(steps + 1):
        disc(px, w, h, x0 + (x1 - x0) * s // steps,
             y0 + (y1 - y0) * s // steps, r, rgb)


def halve(w, h, px):
    """2x2 box average. Drawing at full size and shrinking afterwards is what
    gives the trace smooth edges without any antialiasing code."""
    ow, oh = w // 2, h // 2
    out = bytearray(ow * oh * 3)
    for y in range(oh):
        r0, r1 = (2 * y) * w * 3, (2 * y + 1) * w * 3
        for x in range(ow):
            a, b = r0 + 6 * x, r1 + 6 * x
            o = (y * ow + x) * 3
            for c in range(3):
                out[o + c] = (px[a + c] + px[a + 3 + c] +
                              px[b + c] + px[b + 3 + c]) // 4
    return ow, oh, out


def build_reveal_gif():
    if not os.path.exists(REVEAL_PATH):
        print("note: no %s, skipping the reveal GIF (rerun /tmp/fruitsim)"
              % REVEAL_PATH)
        return 0
    if not shutil.which("magick") and not shutil.which("convert"):
        print("note: ImageMagick not found, keeping the reveal GIF as committed."
              "\n      Install it (brew install imagemagick) to regenerate.")
        return 0

    pts = []
    with open(REVEAL_PATH) as fh:
        for line in fh:
            n, x, y, down = (int(v) for v in line.split())
            pts.append((n, x, y, bool(down)))

    # Where the signer appears, found by looking rather than by counting
    # strokes. detect_cover_word in main/main.c wants four pen lifts and a wide
    # enough shape, and it is deliberately lenient because it opens the decoy
    # rather than the real keys, so it fires partway through the last letter.
    # The walk keeps drawing after that, onto a passphrase keyboard, and a trace
    # over those taps would show a gesture being made at a screen that is no
    # longer listening for one. So the GIF ends where the screen changes.
    first = read_ppm(REVEAL_FRAMES % pts[0][0])[2]
    reveal = None
    for n, _, _, _ in pts:
        src = REVEAL_FRAMES % n
        if not os.path.exists(src):
            continue
        cur = read_ppm(src)[2]
        moved = sum(1 for a, b in zip(cur[::997], first[::997]) if a != b)
        if moved > len(cur[::997]) // 5:
            reveal = n
            break
    if reveal is None:
        print("note: the reveal never happened in the captured frames, "
              "skipping the GIF")
        return 0

    # ...and the reveal is only the FIRST frame of it. The signer opens with an
    # animation of its own -- the fingerprint scrambles mid screen, flies into
    # its pill, the four tile captions arrive -- so ending on the reveal held
    # the loop on a home page reading 00000000 under four unlabelled icons.
    # Reported from the bench, and correctly: that frame is not the signer, it
    # is the signer a fortieth of a second old.
    #
    # So walk forward to where the screen stops changing. Not by counting
    # frames, for the same reason the reveal itself is found by looking: the
    # opening is LVGL's to time and a count here would drift the first time it
    # moves. The 20% guard is the reveal test again, backwards -- if the walk
    # navigates somewhere else before the screen settles, stop at the frame
    # before it, never hold on a screen the gesture did not open.
    seq, base = [], None
    for n, _, _, _ in pts:
        if n < reveal:
            continue
        src = REVEAL_FRAMES % n
        if not os.path.exists(src):
            continue
        cur = read_ppm(src)[2][::499]
        if base is None:
            base = cur
        elif sum(1 for a, b in zip(cur, base) if a != b) > len(base) // 5:
            break                                # a different screen; stop here
        seq.append((n, cur))

    # Backwards from the end, over the frames that are merely being held. What
    # is left is the frame the animation finished on, and the hold below is
    # what gives it its beat -- carrying the device's own wait as GIF frames
    # would only make the file bigger for the same picture.
    settled = seq[-1][0]
    still = 0
    while len(seq) > 1:
        a, b = seq[-2][1], seq[-1][1]
        if sum(1 for x, y in zip(a, b) if x != y) > REVEAL_STILL:
            break
        seq.pop()
        settled, still = seq[-1][0], still + 1
    if still < REVEAL_TAIL_MIN:
        print("note: the signer was still moving when the recording stopped "
              "(%d still frames); give sim_main.c's reveal pump more tail"
              % still)

    pts = [p for p in pts if p[0] <= settled]

    live = theme_colour("WT_INK")                # the stroke being drawn
    done = theme_colour("WT_MUT")                # strokes already finished
    halo = theme_colour("WT_BG")                 # see below
    tmp = []
    strokes, cur = [], []

    for n, x, y, down in pts:
        if down:
            cur.append((x, y))
        elif cur:
            strokes.append(cur)
            cur = []
        if n >= reveal:                          # the signer, drawn on by nothing
            strokes, cur = [], []

        if n % (REVEAL_STEP if n < reveal else REVEAL_TAIL_STEP) \
                and n != pts[-1][0]:
            continue

        src = REVEAL_FRAMES % n
        if not os.path.exists(src):
            continue
        w, h, frame = read_ppm(src)
        px = bytearray(frame)

        # Halos first, all of them, then the strokes. The menu art is a sunset
        # over a neon grid, so a bare line disappears into whichever band it
        # crosses. Laying every halo down before any stroke stops a later
        # stroke's halo from biting a chunk out of an earlier one where the
        # letters cross.
        for st in strokes + ([cur] if cur else []):
            for i in range(1, len(st)):
                segment(px, w, h, st[i - 1], st[i], 6, halo)
        if cur:
            disc(px, w, h, cur[-1][0], cur[-1][1], 10, halo)

        for st in strokes:
            for i in range(1, len(st)):
                segment(px, w, h, st[i - 1], st[i], 4, done)
        for i in range(1, len(cur)):
            segment(px, w, h, cur[i - 1], cur[i], 4, live)
        if cur:
            disc(px, w, h, cur[-1][0], cur[-1][1], 8, live)

        ow, oh, small = halve(w, h, px)
        out = os.path.join(SRC, "sim_gif_%03d.ppm" % n)
        with open(out, "wb") as fh:
            fh.write(b"P6\n%d %d\n255\n" % (ow, oh))
            fh.write(bytes(small))
        tmp.append(out)

    if len(tmp) < 2:
        print("note: only %d reveal frames, skipping the GIF" % len(tmp))
        return 0

    im = shutil.which("magick") or shutil.which("convert")
    cmd = ([im, "-loop", "0", "-delay", str(REVEAL_DELAY)] + tmp[:-1] +
           ["-delay", str(REVEAL_HOLD), tmp[-1],
            "-layers", "OptimizePlus", REVEAL_GIF])
    os.makedirs(os.path.dirname(REVEAL_GIF), exist_ok=True)
    if subprocess.call(cmd) != 0:
        sys.stderr.write("ImageMagick failed building %s\n" % REVEAL_GIF)
        return 1
    for f in tmp:
        os.unlink(f)

    print("%-34s <- %d frames, %.1f KB"
          % (os.path.relpath(REVEAL_GIF, ROOT), len(tmp),
             os.path.getsize(REVEAL_GIF) / 1024.0))
    return 0


def md_text():
    out = ["<!-- Generated by tools/gen_docs_shots.py. Do not edit by hand:",
           "     the captions live in that file so they cannot drift from the",
           "     screenshots, and every screenshot is a real simulator frame. -->",
           "",
           "# Walkthrough",
           "",
           "The checks to make before this signer holds anything you care "
           "about. Every screenshot here is a frame the simulator rendered "
           "from the current firmware, so what you see is what the device "
           "draws.",
           "",
           # The sibling. docs/guide.html covers the same device organised by
           # topic, and neither file named the other, so a reader who found one
           # could not tell whether the other was stale or the same text twice.
           "This is the device in order, screen by screen. "
           "[The guide](guide.html) covers the same ground by topic: verify, "
           "build, flash, storage.",
           "",
           # The three rules every page below assumes. They were each stated
           # somewhere in the middle of a step, which is where a reader who
           # opens the device before the docs never meets them: the first one
           # sat in the third caption, after the passphrase had been typed.
           "Three rules first. Everything below assumes them.",
           "",
           "1. Every passphrase opens keys. There is no wrong passphrase "
           "error, and there never will be.",
           "2. The fingerprint on the home screen is how you tell which keys "
           "you opened.",
           "3. This signer is never online. Your coordinator does all the "
           "talking to the network.",
           "",
           # Setup in order, said once before the screens. Readers asked for
           # one list instead of every option weighed side by side; the
           # storage choice is a step of it, and the guide's Create your keys
           # carries the same list with what each choice means.
           "Setup in order: draw K I S S, choose NEW SEED WORDS, choose where "
           "the signer keeps them (FLASH, SD CARD or AMNESIC), make them with "
           "CAMERA AND TAPS, write them on paper, set a passphrase and write "
           "it on a second paper kept apart, check both papers with VERIFY "
           "FULL BACKUP, then draw YOUR DRAWING. Every day after "
           "that: make your drawing, tap once, type your "
           "passphrase. DICE OR COIN and BLIND DRAW are optional, and "
           "[the guide](guide.html#firstboot) says what each choice means.",
           ""]
    for title, intro, items in SECTIONS:
        out += ["## " + title, "", intro, ""]
        for name, _, caption in items:
            # alt describes the picture, the caption below says why it
            # matters. Repeating the caption as alt makes a screen reader
            # read every sentence on this page twice.
            alt = name.split("-", 1)[1].replace("-", " ")
            out += ["![KISS screen: %s](shots/%s.png)" % (alt, name),
                    "", caption, ""]
    out += ["---", "",
            "Regenerate with `bash tools/gen_docs_shots.sh`.", ""]
    return "\n".join(out)


def write_md():
    text = md_text()
    with open(MD, "w") as fh:
        fh.write(text)
    return len(text.split("\n"))


def check():
    """Manifest vs sim_main.c: catch a save() renamed out from under us."""
    with open(SIM) as fh:
        src = fh.read()
    saved = set(re.findall(r'save\("/tmp/(sim_[a-z0-9_]+)\.ppm"\)', src))
    want = [f for _, f in targets()]
    gone = [f for f in want if f not in saved]
    if gone:
        sys.stderr.write(
            "docs screenshots reference frames sim_main.c no longer saves:\n"
            "  %s\n"
            "either restore the save() or update SECTIONS in %s\n"
            % ("\n  ".join(gone), os.path.relpath(__file__, ROOT)))
        return 1
    dupes = [f for f in set(want) if want.count(f) > 1]
    print("ok: %d screenshots, %d distinct frames, all present in %s%s"
          % (len(want), len(set(want)), os.path.relpath(SIM, ROOT),
             " (reused: %s)" % ", ".join(sorted(dupes)) if dupes else ""))

    # The reveal GIF has no save() to look for, so check its own machinery:
    # the capture switch in the walk, and the file it produced. Losing either
    # would leave the README pointing at a picture nothing regenerates.
    if "g_seq_on = 1" not in src:
        sys.stderr.write(
            "sim_main.c no longer records the reveal (g_seq_on is never set),\n"
            "so docs/media/kiss-reveal.gif cannot be regenerated.\n")
        return 1
    if not os.path.exists(REVEAL_GIF):
        sys.stderr.write("%s is missing, rerun tools/gen_docs_shots.sh\n"
                         % os.path.relpath(REVEAL_GIF, ROOT))
        return 1

    # A picture nobody links to is a picture nobody notices going wrong.
    linked = ""
    for doc in ("README.md", "docs/guide.html", "docs/walkthrough.md"):
        p = os.path.join(ROOT, doc)
        if os.path.exists(p):
            with open(p) as fh:
                linked += fh.read()
    orphans = [rel for rel, _ in LEGACY
               if os.path.basename(rel) not in linked]
    if os.path.basename(REVEAL_GIF) not in linked:
        orphans.append(os.path.relpath(REVEAL_GIF, ROOT))
    if orphans:
        print("note: generated but not referenced by any doc: %s"
              % ", ".join(orphans))

    # The other direction, and it is the one that mattered. The check above
    # asks "is every picture linked", which is a note. Nothing asked "is every
    # linked picture still MADE" -- so when the stroke picker was deleted,
    # 02c-duress-pick.png and 02d-duress-draw.png stopped being generated,
    # stayed on disk from their last run, stayed linked from walkthrough.md,
    # and went on describing a screen the firmware no longer had. Green the
    # whole time. An owner reading the walkthrough was told to choose a stroke
    # the device would not let them choose, which is most of the reason the
    # request kept coming back.
    #
    # A stale file on disk is invisible; a stale file the docs SHOW is a lie.
    # This fails.
    made = {os.path.basename(p) for p, _ in targets()}
    made |= {os.path.basename(rel) for rel, _ in LEGACY}
    made.add(os.path.basename(REVEAL_GIF))
    stale = sorted({m.group(1) for m in re.finditer(
        r'[\w./-]*?([\w-]+\.(?:png|gif))', linked)} - made)
    if stale:
        sys.stderr.write(
            "docs reference pictures nothing generates any more:\n  %s\n"
            "Either add them back to the manifest above, or take them out of\n"
            "the docs -- a picture the docs still show is a screen the reader\n"
            "believes exists.\n" % "\n  ".join(stale))
        return 1

    # A caption fixed in the page instead of in SECTIONS reads right until the
    # next render puts the old words back. On 2026-12-11 one was.
    for p, text in ((MD, md_text()),
                    (os.path.join(REVIEW, "index.md"), review_index_text())):
        with open(p) as fh:
            if fh.read() != text:
                sys.stderr.write(
                    "%s is not what %s writes.\n"
                    "Change the words in the script, then run it.\n"
                    % (os.path.relpath(p, ROOT), os.path.relpath(__file__, ROOT)))
                return 1
    return 0


# The TESTNET and SIGNET dot breathes for as long as the home screen is up, so
# how bright it is in a picture depends on how many frames the walk ran before
# it. These boxes (x0, y0, x1, y1) hold that dot and nothing else.
BREATHING = {
    "sim_home_testnet": (326, 49, 346, 69),
    "sim_home_signet": (334, 49, 355, 70),
}


def read_png(path):
    """(w, h, rgb) of a PNG write_png made: truecolour, filter 0 throughout."""
    with open(path, "rb") as fh:
        data = fh.read()
    i, idat, w, h = 8, b"", 0, 0
    while i < len(data):
        n = struct.unpack(">I", data[i:i + 4])[0]
        tag, body = data[i + 4:i + 8], data[i + 8:i + 8 + n]
        if tag == b"IHDR":
            w, h, depth, colour = struct.unpack(">IIBB", body[:10])
            if (depth, colour) != (8, 2):
                raise ValueError("%s: not written by this script" % path)
        elif tag == b"IDAT":
            idat += body
        i += 12 + n
    raw, step = zlib.decompress(idat), w * 3 + 1
    if len(raw) != h * step or any(raw[y * step] for y in range(h)):
        raise ValueError("%s: not written by this script" % path)
    return w, h, b"".join(raw[y * step + 1:(y + 1) * step] for y in range(h))


def same_picture(a, b, box=None):
    """Are two (w, h, rgb) the same, leaving out what is inside box?"""
    if a[:2] != b[:2]:
        return False
    w, h = a[:2]
    for y in range(h):
        ra, rb = a[2][y * w * 3:(y + 1) * w * 3], b[2][y * w * 3:(y + 1) * w * 3]
        if box and box[1] <= y < box[3]:
            ra = ra[:box[0] * 3] + ra[box[2] * 3:]
            rb = rb[:box[0] * 3] + rb[box[2] * 3:]
        if ra != rb:
            return False
    return True


def fresh_selftest():
    """One pixel must count, unless it is inside the box."""
    a = (40, 30, bytes(40 * 30 * 3))

    def dot(x, y):
        px = bytearray(a[2])
        px[(y * 40 + x) * 3 + 2] = 1
        return 40, 30, bytes(px)

    box = (10, 5, 20, 15)
    assert same_picture(a, a) and same_picture(a, a, box)
    assert not same_picture(a, dot(12, 7))
    assert same_picture(a, dot(10, 5), box) and same_picture(a, dot(19, 14), box)
    for x, y in ((9, 5), (20, 5), (10, 4), (10, 15), (0, 0), (39, 29)):
        assert not same_picture(a, dot(x, y), box), (x, y)


def fresh(axis=None):
    """Fail when a committed picture is not what the last walk drew."""
    fresh_selftest()
    want = list(review_targets(axis) if axis else targets())
    old = []
    for path, frame in want:
        src = os.path.join(SRC, frame + ".ppm")
        if not os.path.exists(src):
            sys.stderr.write("no frame %s: run the walk first\n" % src)
            return 1
        if not os.path.exists(path) or not same_picture(
                read_png(path), read_ppm(src), BREATHING.get(frame)):
            old.append(os.path.relpath(path, ROOT))
    if old:
        sys.stderr.write(
            "%d of %d pictures no longer match the screen they show:\n  %s\n"
            "run  bash tools/gen_docs_shots.sh  and commit what moves\n"
            % (len(old), len(want), "\n  ".join(old)))
        return 1
    print("ok: all %d%s pictures match the screens"
          % (len(want), " " + axis if axis else ""))
    return 0


def main():
    if "--check" in sys.argv:
        return check()
    if "--fresh" in sys.argv:
        return fresh(*sys.argv[sys.argv.index("--fresh") + 1:][:1])
    if "--axis-list" in sys.argv:
        # For tools/gen_docs_shots.sh. Space separated so the shell can loop
        # it without holding a copy of the axis names itself. Parked axes go to
        # stderr with their reason -- skipping one quietly is how a release ends
        # up publishing a set nobody noticed had stopped being rendered.
        for a in AXES:
            if a not in live_axes():
                sys.stderr.write("skipping axis %s: %s\n" % (a, AXES[a]["parked"]))
        print(" ".join(live_axes()))
        return 0
    if "--axis-env" in sys.argv:
        # For tools/gen_docs_shots.sh. Printing KEY=VALUE lines that the shell
        # feeds to `env`, so the environment lives in AXES and nowhere else.
        axis = sys.argv[sys.argv.index("--axis-env") + 1]
        for k, v in AXES[axis]["env"].items():
            print("%s=%s" % (k, v))
        return 0
    if "--review" in sys.argv:
        return write_review(sys.argv[sys.argv.index("--review") + 1])
    if "--review-index" in sys.argv:
        return write_review_index()

    missing = sorted({f for _, f in targets()
                      if not os.path.exists(os.path.join(SRC, f + ".ppm"))})
    if missing:
        sys.stderr.write(
            "no frame for: %s\n"
            "run the simulator first:  bash sim/build_sim.sh && /tmp/fruitsim\n"
            % ", ".join(missing))
        return 1

    total, cache = 0, {}
    for path, frame in targets():
        if frame not in cache:
            w, h, px = read_ppm(os.path.join(SRC, frame + ".ppm"))
            if (w, h) != (800, 480):
                sys.stderr.write("%s: want 800x480, got %dx%d\n" % (frame, w, h))
                return 1
            cache[frame] = (w, h, px)
        w, h, px = cache[frame]
        os.makedirs(os.path.dirname(path), exist_ok=True)
        n = write_png(path, w, h, px)
        total += n
        print("%-34s <- %-20s %6.1f KB"
              % (os.path.relpath(path, ROOT), frame, n / 1024.0))

    if build_reveal_gif():
        return 1

    lines = write_md()
    print("%d screenshots from %d frames, %.0f KB"
          % (len(list(targets())), len(cache), total / 1024.0))
    print("%d lines -> %s" % (lines, os.path.relpath(MD, ROOT)))
    write_stamp()
    return 0


def write_stamp():
    """Record which commit these frames were rendered from.

    Without this the only evidence a regeneration ran is a picture whose bytes
    changed -- so a run that moves nothing leaves no trace, and
    check_docs_fresh.py goes on reporting a gap that has already been closed.
    On the release line that check is fatal, so the missing evidence would
    have been unfixable except by editing a PNG.

    The sha is the last commit that touched a SCREEN -- main/ and
    sim/sim_main.c -- and not HEAD, which is what it used to be.

    HEAD does not terminate. Writing HEAD makes the stamp differ from the
    committed one the moment any commit lands, so make_web_release.sh sees a
    dirty docs/shots, says "commit them, then rerun", and that commit moves
    HEAD again. The next run stamps the commit that was just made. There is no
    exit: a stamp can never equal a commit that does not exist until the stamp
    is committed, so the release line could only ever be crossed with
    SKIP_SHOTS=1. It cost two full release runs before anyone read the second
    message closely enough to notice it was the first one again.

    The screen commit terminates, and measures the same thing. It is what
    tools/check_docs_fresh.py compares against -- UI commits newer than the
    stamp -- so nothing downstream changes meaning. And the commit that saves
    the stamp touches neither main/ nor sim/sim_main.c, so the next run writes
    the same sha and the tree comes back clean.

    A tree with no screen commits at all falls back to HEAD. If the tree was
    dirty the frames show more than any commit does, which is the honest
    reading either way: the pictures are at least as new as this one.
    """
    sha = subprocess.run(
        ["git", "-C", ROOT, "log", "-1", "--format=%H", "--",
         "main/", "sim/sim_main.c"],
        capture_output=True, text=True)
    if sha.returncode != 0 or not sha.stdout.strip():
        sha = subprocess.run(["git", "-C", ROOT, "rev-parse", "HEAD"],
                             capture_output=True, text=True)
    if sha.returncode != 0 or not sha.stdout.strip():
        return
    path = os.path.join(OUT, ".rendered")
    with open(path, "w") as f:
        f.write(sha.stdout.strip() + "\n")
    print("rendered from %s -> %s" % (sha.stdout.strip()[:8],
                                      os.path.relpath(path, ROOT)))


if __name__ == "__main__":
    sys.exit(main())
