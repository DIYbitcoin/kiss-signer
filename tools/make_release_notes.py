#!/usr/bin/env python3
"""Generate the fixed GitHub Release body for the current KISS release."""

from __future__ import annotations

import gen_boards
import json
import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
CHANGELOG = ROOT / "CHANGELOG.md"
RELEASE_JSON = ROOT / "docs/installer/release.json"
NOTES_OUT = ROOT / "docs/installer/release-notes.md"


def changelog_section(version: str) -> str:
    text = CHANGELOG.read_text(encoding="utf-8")
    pattern = re.compile(
        rf"^## \[{re.escape(version)}\][^\n]*\n(?P<body>.*?)(?=^## \[|\Z)",
        re.M | re.S,
    )
    match = pattern.search(text)
    if not match:
        raise SystemExit(f"missing CHANGELOG.md section for {version}")
    return match.group("body").strip()


def release_meta() -> dict:
    if not RELEASE_JSON.exists():
        raise SystemExit("missing docs/installer/release.json; run tools/make_web_release.sh first")
    return json.loads(RELEASE_JSON.read_text(encoding="utf-8"))


def code_block(lang: str, body: str) -> str:
    return f"```{lang}\n{body.rstrip()}\n```"


def boards(meta: dict) -> list:
    """(name, model, merged image, sha256, card image) per board, the Guition
    first. A release.json from before the boards list describes the Guition
    alone, at its top level."""
    listed = meta.get("boards") or [{
        "name": "Guition 4.3in", "model": meta.get("board", "Guition JC4880P443C"),
        "browserFirmware": meta["browserFirmware"],
    }]
    out = []
    for b in listed:
        merged = Path(b["browserFirmware"]["path"]).name
        # The card image. NOT the merged one: the device looks for the app
        # descriptor 32 bytes in, and a merged image has the bootloader there,
        # so the FIRMWARE screen reports "nothing to install" for it every time.
        card = merged[:-len(".bin")] + "-update.bin"
        out.append((b["name"], b["model"], merged,
                    b["browserFirmware"].get("sha256", "unknown"), card))
    return out


def changelog_summary(version: str) -> str:
    """The changelog entry's prose and a link to the whole entry.

    The entry's lists are commit subjects ("Give the arrow action the gap it
    draws"), written for the history, not for a device owner, and on beta11
    they ran to 199 lines. The prose above them already says in plain words
    what changed on the device, so the release page carries that alone and
    counts the rest."""
    body = changelog_section(version)
    # The prose runs up to the counts table or the first section.
    prose = re.split(r"^(?:\| |### )", body, maxsplit=1, flags=re.M)[0].strip()
    # GitHub shows every newline in a release body as a line break, so the
    # changelog's 72-column wrap would break each sentence mid-line there.
    out = [" ".join(para.split("\n")) for para in prose.split("\n\n")
           if para.strip()]
    count = sum(1 for line in body.splitlines() if line.startswith("- "))
    full = (f"https://github.com/DIYbitcoin/kiss-signer/blob/v{version}/"
            "CHANGELOG.md")
    out.append(f"All {count} changes are listed in the "
               f"[full changelog]({full}).")
    return "\n\n".join(out)


def board_label(name: str, model: str) -> str:
    """'Guition 4.3in (JC4880P443C)': the model without the maker twice."""
    maker = name.split()[0]
    if model.startswith(maker + " "):
        model = model[len(maker) + 1:]
    return f"{name} ({model})"


def render(version: str) -> str:
    meta = release_meta()
    auth = meta.get("authenticity", {})
    fingerprint = auth.get("gpgFingerprint", "REPLACE-WITH-RELEASE-KEY-FINGERPRINT")
    commit = meta.get("commit", "unknown")
    images = boards(meta)
    offline = f"kiss-signer-{version}-offline.zip"
    site = "https://diybitcoin.github.io/kiss-signer"

    hardware = {b["id"]: b for b in json.loads(gen_boards.DATA.read_text())["boards"]}
    compatibility = ", ".join(f'{b["name"]} ({hardware[b["id"]]["chips"]})'
                              for b in meta["boards"])
    names = [name for name, *_ in images]
    which = (names[0] if len(names) == 1
             else ", ".join(names[:-1]) + " and " + names[-1])

    # grouped the way Sparrow prints it, halves split by a double space
    blocks = [fingerprint[i:i + 4] for i in range(0, len(fingerprint), 4)]
    fp_grouped = (" ".join(blocks[:5]) + "  " + " ".join(blocks[5:])
                  if len(blocks) == 10 else fingerprint)


    files = "\n".join(
        ["| Board | Flash over USB | SD card update |",
         "| --- | --- | --- |"]
        + [f"| {board_label(name, model)} | `{merged}` | `{card}` |"
           for name, model, merged, _, card in images])
    hashes = "\n".join(f"- {name}: `{digest}`"
                       for name, _, _, digest, _ in images)

    return f"""# KISS Signer {version}

> **Experimental beta. Use test funds only.** Never enter real recovery words or a real passphrase in a browser.

## What's new

{changelog_summary(version)}

## Should I update?

This release is for people testing the {which}. Check your model and chip revision before installing. If they do not match, stop.

## Known limitations

Supported ESP32-P4 boards and chip revisions — {compatibility}. Internal flash is unencrypted. [Unsigned development builds]({site}/test/) are separate.

## How to update

Already on beta8 or later? Copy your board's SD card update file (table below) to the root of a card, then on the device open SETTINGS → DEVICE → FIRMWARE and slide to install. This keeps your seed words and settings.

New board or beta7 and earlier? **USB installation erases the device, including keys.** Verify your backup first. Open the [installer]({site}/#install) in desktop Chrome or Brave and use a USB-C to USB-C data cable.

The offline zip below includes the guide for this version. For the current release, [open the beginner guide]({site}/guide.html).

The guide also covers flashing from a computer with [no internet]({site}/guide.html#offline) and from the [command line]({site}/guide.html#esptool).

## Files

{files}

Also here: `SHA256SUMS` with its signature `SHA256SUMS.asc`, the release key `kiss_signer_pgp.asc`, `release.json` for tools, and `{offline}` with its `.asc`, the install page and firmware in one file for a computer with no internet.

## Verify

In [Sparrow](https://sparrowwallet.com): Tools → Verify Download, then Browse… beside Public Key for `kiss_signer_pgp.asc` and beside Signature for `SHA256SUMS.asc` (or `{offline}.asc`). It must say Ready to install, and holding the pointer over Signed By must show the fingerprint `{fp_grouped}`, which must also match the one on the [@KISS_signer](https://x.com/KISS_signer) profile on X, off GitHub.

SHA256 of each Flash over USB file:

{hashes}

Release commit: `{commit}`
"""


def check() -> int:
    """The committed notes against what this script would write today.

    These notes are generated from the changelog entry and from
    release.json, and they are published: they are the body of the GitHub
    release and the copy inside the offline installer. So an edit to the
    changelog entry AFTER a release leaves the published notes describing
    something else, and nothing noticed. That happened on the beta10 entry
    and was caught by hand, which is not a mechanism.

    A file that names an OLDER version is not a failure. Between a version
    bump and the release build that regenerates it, that is simply where a
    release is, and failing there would make the gate red for a whole
    normal step of the process.
    """
    if not NOTES_OUT.is_file():
        print(f"no {NOTES_OUT.relative_to(ROOT)} yet")
        return 0
    have = NOTES_OUT.read_text(encoding="utf-8")
    first = have.splitlines()[0] if have else ""
    if VERSION not in first:
        print(f"release notes are still for {first.lstrip('# ').strip()!r}, "
              f"and VERSION says {VERSION}: not regenerated since the bump, "
              f"which the release build does.")
        return 0
    if have == render(VERSION):
        print(f"release notes match the changelog and release.json "
              f"({VERSION})")
        return 0
    print(f"FAIL: {NOTES_OUT.relative_to(ROOT)} is not what this script "
          f"writes today.")
    print("      The published notes and the changelog disagree. Regenerate:")
    print("      python3 tools/make_release_notes.py --write")
    return 1


def main() -> int:
    arg = sys.argv[1] if len(sys.argv) > 1 else ""
    if arg == "--check":
        return check()
    notes = render(VERSION)
    if arg in {"-w", "--write"}:
        NOTES_OUT.write_text(notes, encoding="utf-8")
        print(f"wrote {NOTES_OUT.relative_to(ROOT)}")
    else:
        sys.stdout.write(notes)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
