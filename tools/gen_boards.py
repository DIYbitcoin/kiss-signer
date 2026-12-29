#!/usr/bin/env python3
"""Generate release board lists and version labels from docs/boards.json
and the installer release manifest for the README, guide and install page.
Run with --check to report stale content without rewriting it.
"""

from html import escape
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / "docs" / "boards.json"
INDEX = ROOT / "docs" / "index.html"
RELEASE = ROOT / "docs" / "installer" / "release.json"

BLOCK = re.compile(r"(<!-- boards:start[^>]*-->\n)(.*?)(^[ \t]*<!-- boards:end -->)", re.S | re.M)
INDENT = "          "


def label(b):
    w, h = b["screen"]
    # "an 800", "a 1024": the article follows how the number is said.
    article = "an" if str(w)[0] == "8" or str(w).startswith("11") or str(w).startswith("18") else "a"
    text = f'<b>{b["name"]}</b>, the {b["model"]}, with {article} {w} by {h} screen.'
    if b.get("chips_note"):
        text += f' This release is for {b["chips"]} chips only.'
    return text


def maker_list(boards):
    """Waveshare 4.3in or 5in: one maker's boards share its name once."""
    groups = []
    for b in boards:
        maker, _, size = b["name"].partition(" ")
        if groups and groups[-1][0] == maker:
            groups[-1][1].append(size)
        else:
            groups.append((maker, [size]))
    parts = [f"{maker} {' or '.join(sizes)}" for maker, sizes in groups]
    return ", ".join(parts)


def render(boards, offline=False):
    out = []
    release = [b for b in boards if b["build"] == "release"]
    # The chip rule is said once when every release board shares it, and on
    # each row only when they differ.
    chips = {b["chips"] for b in release}
    if len(chips) == 1:
        out.append(f'{INDENT}<p class="hint">This release is for {chips.pop()} chips only.</p>')
    for b in release:
        b = dict(b, chips_note=len({r["chips"] for r in release}) > 1)
        out += [
            f'{INDENT}<label class="ack-row">',
            f'{INDENT}  <input type="radio" name="board" value="{b["id"]}">',
            f'{INDENT}  <span>{label(b)}</span>',
            f'{INDENT}</label>',
        ]
    tests = [b for b in boards if b["build"] == "test"]
    if tests and not offline:
        out.append(f'{INDENT}<p class="hint">{maker_list(tests)}, or another chip revision? '
                   'Check whether an unsigned test build exists on the '
                   '<a href="test/">test installer</a>.</p>')
    return "\n".join(out) + "\n"


def problems(boards):
    found = []
    ids = [b["id"] for b in boards]
    if len(ids) != len(set(ids)):
        found.append("docs/boards.json lists a board id twice")
    for b in boards:
        if b.get("build") not in ("release", "test"):
            found.append(f"board {b.get('id')!r}: build must be release or test")
    try:
        release = json.loads(RELEASE.read_text())
    except (OSError, ValueError) as exc:
        return found + [f"cannot read {RELEASE.relative_to(ROOT)}: {exc}"]
    carried = {b.get("id") for b in release.get("boards", [])}
    by_id = {b["id"]: b for b in release["boards"]}
    for board in boards:
        if board["build"] != "release" or board["id"] not in by_id:
            continue
        actual = by_id[board["id"]]
        maker = board["name"].split()[0]
        if actual["name"] != board["name"] or actual["model"] != f"{maker} {board['model']}":
            found.append(f"{board['id']}: name or model differs from release.json")
    listed = {b["id"] for b in boards if b.get("build") == "release"}
    for missing in sorted(carried - listed):
        found.append(f"release.json carries {missing!r}, which docs/boards.json does not list as release")
    for extra in sorted(listed - carried):
        found.append(f"docs/boards.json marks {extra!r} release, which release.json does not carry")
    return found


def shopping(boards, version, markdown=False):
    released = [b for b in boards if b["build"] == "release"]
    if markdown:
        rows = [f"**Release {version}**", "", "| Board | Model | ESP32-P4 chip |", "|---|---|---|"]
        for b in released:
            rows.append(f'| [{b["name"]}]({b["product"]}) | `{b["model"]}` | {b["chips"]} |')
    else:
        rows = ['<ul class="board-list">']
        for b in released:
            rows.append(f'<li><strong>{escape(b["name"])} · {escape(b["chips"])} chip</strong>'
                        f'<code>{escape(b["model"])}</code>'
                        f'<a href="{escape(b["product"])}">View {escape(b["name"])} listings and photos ↗</a></li>')
        rows.append("</ul>")
    return "\n".join(rows)


def main():
    check = "--check" in sys.argv[1:]
    boards = json.loads(DATA.read_text())["boards"]
    bad = problems(boards)
    if bad:
        sys.exit("\n".join(bad))
    version = json.loads(RELEASE.read_text())["version"]
    if not re.fullmatch(r"[0-9A-Za-z.-]+", version):
        sys.exit("Invalid release version")
    hardware = re.compile(r"(<!-- hardware:start -->\n)(.*?)(^[ \t]*<!-- hardware:end -->)", re.S | re.M)
    stamp = re.compile(r"(<!-- release:start -->)(.*?)(<!-- release:end -->)")
    targets = {
        INDEX: [(BLOCK, render(boards)), (stamp, version)],
        ROOT / "README.md": [(hardware, shopping(boards, version, True) + "\n")],
        ROOT / "docs/guide.html": [(hardware, shopping(boards, version) + "\n"), (stamp, version)]
    }
    for path, blocks in targets.items():
        original = page = path.read_text()
        for pattern, replacement in blocks:
            matches = list(pattern.finditer(page))
            if len(matches) != 1:
                sys.exit(f"{path}: expected exactly one {pattern.pattern} block")
            m = matches[0]
            page = page[:m.start(2)] + replacement + page[m.end(2):]
        if original != page:
            if check:
                bad.append(f"{path.name} is stale. Run python3 tools/gen_boards.py")
            else:
                path.write_text(page)
    if bad:
        sys.exit("\n".join(bad))
    print(f"Board lists and version labels match release {version}")


if __name__ == "__main__":
    main()
