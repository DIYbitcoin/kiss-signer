#!/usr/bin/env python3
"""Every button and menu the docs name must still be on the signer's screen.

The guide, the README and the walkthrough name screens in capitals, the way
the device prints them: SETTINGS -> DEVICE -> FIRMWARE, SCAN A QR, SLIDE TO
SIGN. When the firmware renames one, nothing told the docs. On 2026-12-05 the
guide still said SCAN MY BACKUP two months after the button became SCAN A QR,
"SETTINGS -> FIRMWARE" after the row moved under DEVICE, and "hold to sign"
on a signer that has only ever said SLIDE TO SIGN.

Check the published guide against the installer commit, and the development
walkthrough against the working tree. Read menu rows from kiss_settings.c:

  * every all-capitals label in bold (<strong> in HTML, ** in Markdown), and
    every all-capitals step of an arrow path (A -> B -> C), must be an
    English string, or one line of one;
  * where the screen says SLIDE TO <X>, the docs must not say "hold to <x>".

A label that is right but not a string (a board model number, a word the C
prints itself) goes in ALLOW with the reason. A failure means the docs or the
firmware changed without the other: fix the docs to say what the screen says.

    python3 tools/check_doc_labels.py              # exit 1 on a stale label
    python3 tools/check_doc_labels.py --selftest   # prove stale labels, menu paths and gestures rejected
"""
import html
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
EN = ROOT / "i18n" / "en.json"

# (path, markdown?) -- the pages someone reads to learn the device
DOCS = [
    ("README.md", True),
    ("docs/guide.html", False),
    ("docs/index.html", False),
    ("docs/installer/release-notes.md", True),
]

# Right, and not an i18n string. Each with why.
ALLOW = {
    "JC4880P443C": "board model number",
    "JC1060P470C": "board model number",
    "TESTNET": "network name, printed by kiss_crypto.c, not translated",
    "SIGNET": "network name, printed by kiss_crypto.c, not translated",
    "MAINNET": "network name, printed by kiss_crypto.c, not translated",
    "OFF": "the home screen's encryption line, printed by kiss_ui.c",
    "ON": "the home screen's encryption line, printed by kiss_ui.c",
    "KISS": "the gesture, not a label",
    "K I S S": "the gesture, spelled out",
    "PSBT": "a format name",
    "BIP39": "a standard's name",
    "USB": "a port, not a label",
}

ARROW = r"\s*(?:&rarr;|→|->)\s*"
MD_ARROW = r"\s*(?:&rarr;|→|->|>)\s*"
CAPS = r"[A-Z0-9][A-Z0-9 '\-]*[A-Z0-9]"


def screen_strings(en: dict) -> set:
    out = set()
    for v in en.values():
        if isinstance(v, str):
            out.add(v.strip())
            out.update(line.strip() for line in v.split("\n"))
    return out


def clean(s: str) -> str:
    s = html.unescape(re.sub(r"<[^>]+>", "", s)).replace("\xa0", " ")
    return re.sub(r"\s+", " ", s).strip().strip(":.,()")


def is_label(s: str) -> bool:
    return len(s) >= 2 and s == s.upper() and re.search(r"[A-Z]{2}", s) is not None


def labels(text: str, md: bool):
    """(line, label) for every capitals label the page names."""
    bold = r"\*\*(.+?)\*\*" if md else r"<strong>(.*?)</strong>"
    split = MD_ARROW if md else ARROW
    for m in re.finditer(bold, text, re.S):
        for part in re.split(split, clean(m.group(1))):
            part = clean(part)
            if is_label(part):
                yield text.count("\n", 0, m.start()) + 1, part
    # Paths outside bold: SETTINGS &rarr; SIGNER &rarr; NETWORK in prose.
    # Bold was read above; blank it so a path in prose cannot run into it.
    prose = re.sub(bold, " | ", text, flags=re.S)
    if not md:
        prose = re.sub(r"<[^>]+>", " ", prose)
    chain = rf"{CAPS}(?:{ARROW}{CAPS})+"
    for m in re.finditer(chain, prose):
        for part in re.split(ARROW, m.group(0)):
            part = clean(part)
            if is_label(part):
                yield None, part


def holds(text: str, verbs: set):
    for m in re.finditer(r"\bhold(?:ing)? to (\w+)", text, re.I):
        if m.group(1).upper() in verbs:
            yield text.count("\n", 0, m.start()) + 1, m.group(0)


def settings_paths(source, en):
    """Derive Settings tab and row labels from the actual firmware definitions."""
    paths = {}
    tabs = re.findall(r"^static void tab_(\w+)\(void\)\s*\{(.*?)^\}", source, re.M | re.S)
    for tab, body in tabs:
        title = en.get("I_TAB_" + tab.upper())
        if title:
            paths[title] = {en[key] for key in re.findall(
                r"\.cap\s*=\s*tr\(STR_(I_ROW_\w+)\)", body)}
    if not any(en["I_ROW_FW"] in rows for rows in paths.values()):
        raise ValueError("Cannot locate the firmware menu row in kiss_settings.c")
    return paths


def bad_paths(text, md, paths):
    # Strip markup before decoding arrow entities. Match only the tab and
    # first row, since the rows may open separate submenus.
    plain = text.replace("**", "") if md else re.sub(r"<[^>]+>", "", text)
    plain = html.unescape(plain).replace("\xa0", " ")
    arrow = r"\s*(?:→|->|>)\s*"
    label = r"[A-Z][A-Z0-9]*(?:\s+[A-Z][A-Z0-9]*\b)*\b"
    for m in re.finditer(r"\bSETTINGS" + arrow + f"({label})(?:{arrow}({label}))?", plain):
        tab, row = (" ".join(x.split()) if x else x for x in m.groups())
        if tab not in paths or (row and row not in paths[tab]):
            yield " ".join(m[0].split())


def check(pages, en, paths=None) -> list:
    strings = screen_strings(en)
    slides = {m.group(1) for s in strings
              for m in [re.match(r"SLIDE TO (\w+)$", s)] if m}
    problems = []
    for name, text, md in pages:
        if paths:
            for path in bad_paths(text, md, paths):
                problems.append(f"{name}: unknown menu path {path!r}")
        seen = set()
        for line, lab in labels(text, md):
            if lab in strings or lab in ALLOW or lab in seen:
                continue
            seen.add(lab)
            where = f"{name}:{line}" if line else name
            problems.append(f"{where}: {lab!r} is not on any screen")
        for line, phrase in holds(text, slides):
            problems.append(f"{name}:{line}: {phrase!r}, the screen says SLIDE")
    return problems


def selftest() -> int:
    en = {"A": "SCAN A QR", "B": "SETTINGS", "I_TAB_DEVICE": "DEVICE",
          "I_TAB_SECURITY": "SECURITY", "I_ROW_FW": "FIRMWARE", "D": "SLIDE TO SIGN"}
    paths = settings_paths("static void tab_device(void) {\n.cap = tr(STR_I_ROW_FW)\n}"
                           "\nstatic void tab_security(void) {\n}", en)
    good = [("g.html", "<strong>SCAN A QR</strong> SETTINGS &rarr; DEVICE &rarr; FIRMWARE", False),
            ("g.md", "**SETTINGS > DEVICE > FIRMWARE**", True)]
    bad = [
        ("b.html", "<strong>SCAN MY BACKUP</strong>", False),
        ("b.html", "SETTINGS &rarr; FIRMWARE", False),
        ("b.md", "**SETTINGS > FIRMWARE**", True),
        ("b.md", "SETTINGS → SECURITY → FIRMWARE", True),
        ("b.md", "then hold to sign", True),
    ]
    if check(good, en, paths):
        print("selftest: a correct page was refused:", check(good, en, paths))
        return 1
    for page in bad:
        if not check([page], en, paths):
            print("selftest: this stale page passed:", page)
            return 1
    print("doc labels selftest: stale labels, menu paths and gestures rejected")
    return 0


def main() -> int:
    if "--selftest" in sys.argv:
        return selftest()
    release = json.loads((ROOT / "docs/installer/release.json").read_text())
    commit = release["commit"]
    if not re.fullmatch("[0-9a-f]{7,40}", commit):
        sys.exit("Expected a release commit hash in release.json")

    def released(path):
        return subprocess.check_output(["git", "show", f"{commit}:{path}"], cwd=ROOT)

    en = json.loads(released("i18n/en.json"))
    pages = [(n, (ROOT / n).read_text(encoding="utf-8"), md) for n, md in DOCS]
    problems = check(pages, en, settings_paths(released("main/kiss_settings.c").decode(), en))
    dev = json.loads(EN.read_text())
    preview = "docs/walkthrough.md"
    problems += check([(preview, (ROOT / preview).read_text(), True)], dev,
                      settings_paths((ROOT / "main/kiss_settings.c").read_text(), dev))
    if released("VERSION").decode().strip() != release["version"]:
        problems.append("The installer version differs from its source commit")
    guide = (ROOT / "docs/guide.html").read_text()
    frames = set(re.findall(r'<img src="((?:release-)?media/[\w.-]+)"', guide))
    if not frames:
        problems.append("No guide screenshots found")
    for src in frames:
        expected = released("docs/media/" + pathlib.Path(src).name)
        target = ROOT / "docs" / src
        if "--refresh-media" in sys.argv and src.startswith("release-media/"):
            target.write_bytes(expected)
        if not target.exists() or target.read_bytes() != expected:
            problems.append(f"{src}: use the guide frame from {commit}, separate from the preview")
    if problems:
        print("the docs name something the signer no longer shows:\n")
        for p in problems:
            print("  FAIL  " + p)
        print("\nSay what the screen says (i18n/en.json), or add a right-but-"
              "not-a-string label to ALLOW in tools/check_doc_labels.py.")
        return 1
    print(f"Release labels, Settings paths and {len(frames)} guide images match {commit}. Preview labels checked separately.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
