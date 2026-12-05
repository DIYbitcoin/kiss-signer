#!/usr/bin/env python3
"""Did two hosts build the same firmware, allowing only the bytes that cannot match?

The release build IS reproducible; its published SHA256 is not, and the two
facts get confused every time somebody checks. ESP-IDF stamps
`esp_app_desc_t.app_elf_sha256` into the image -- a hash of the ELF, debug
sections and all -- and the ELF's debug content depends on the host that made
it. Change one byte there and the image's own trailing SHA256, plus the single
ESP image checksum byte it covers, both change with it. So an arm64 Mac and an
amd64 runner building the same commit produce images whose every instruction
and every data byte is identical and whose sha256sum differs.

Measured that way on 2026-08-29 and never checked again, because nothing could
check it: CI built on one architecture only. A verifier on Apple silicon got a
mismatched hash, no job to compare against, and no way to tell a harmless
window from a real one.

This says which. It compares two images byte for byte and fails on ANY
difference outside the three windows above -- so the arm64 lane proves the
build reproduces rather than asserting it.

    python3 tools/check_repro_match.py A.bin B.bin
    python3 tools/check_repro_match.py --build-dirs DIR_A DIR_B
    python3 tools/check_repro_match.py --release RELEASE.bin BUILD_DIR
    python3 tools/check_repro_match.py --selftest

--build-dirs is the per-board form, one call per board's release build. It
compares every part flasher_args.json says makes up that board's flash -- the
app through the windows above, the bootloader, the partition table and the
ota data byte for byte -- and it refuses two directories that built different
boards before it compares a byte. With two boards there are two app names, and
an image checked against the other board's image differs everywhere, which
reads as a broken toolchain rather than as the wrong pair of files.

--release compares a downloaded release image, the full kiss-signer-VERSION.bin
or the SD card -update.bin, with your own unsigned build of the commit it was
made from: every part at its offset, erased flash between them, and after the
app nothing but its signatures, which only the release key can make.

Exit 0 when the images differ only where they must.
"""
import json
import os
import sys

# esp_app_desc_t follows the 24-byte image header and the 8-byte header of the
# first segment; app_elf_sha256 is at offset 144 inside it. Layout from
# esp_app_format.h, same arithmetic as tools/check_fw_version.py.
DESC_OFF = 0x20
ELF_SHA_OFF = DESC_OFF + 144        # 0xB0
ELF_SHA_LEN = 32

# CONFIG_SECURE_SIGNED_APPS appends nothing here: an UNSIGNED image ends with
# the 32-byte image SHA256, and the byte before it is the ESP image checksum.
# Both are computed over everything above, so both move when the ELF hash does.
IMAGE_SHA_LEN = 32
CHECKSUM_LEN = 1


def windows(size):
    """(start, end) half-open byte ranges that are allowed to differ."""
    return [
        (ELF_SHA_OFF, ELF_SHA_OFF + ELF_SHA_LEN),
        (size - IMAGE_SHA_LEN - CHECKSUM_LEN, size - IMAGE_SHA_LEN),
        (size - IMAGE_SHA_LEN, size),
    ]


def name_of(off, size):
    for (lo, hi), label in zip(windows(size),
                               ("app_elf_sha256", "image checksum",
                                "image sha256")):
        if lo <= off < hi:
            return label
    return None


def compare(a, b):
    """(allowed, offending) byte counts, or a string when they cannot compare."""
    if len(a) != len(b):
        return f"images differ in LENGTH: {len(a)} vs {len(b)} bytes"
    if len(a) < DESC_OFF + 256:
        return f"image too short to hold an app descriptor: {len(a)} bytes"
    allowed = 0
    offending = []
    for off in range(len(a)):
        if a[off] == b[off]:
            continue
        if name_of(off, len(a)):
            allowed += 1
        else:
            offending.append(off)
    return allowed, offending


def load_parts(build_dir):
    """(app file, {offset: file}) from a build's flasher_args.json, or a string
    saying why that directory cannot be compared."""
    path = os.path.join(build_dir, "flasher_args.json")
    try:
        with open(path, encoding="utf-8") as f:
            args = json.load(f)
    except (OSError, ValueError) as exc:
        return f"{path}: {exc}"
    app = (args.get("app") or {}).get("file")
    parts = args.get("flash_files") or {}
    if not app or app not in parts.values():
        return f"{path} names no app among its flash files"
    return app, parts


def compare_dirs(dir_a, dir_b):
    """(lines, failed) for two release build directories of one board."""
    got_a, got_b = load_parts(dir_a), load_parts(dir_b)
    for got in (got_a, got_b):
        if isinstance(got, str):
            return [f"FAIL: {got}"], True
    app_a, parts_a = got_a
    app_b, parts_b = got_b
    if app_a != app_b:
        return [f"FAIL: {dir_a} built {app_a} and {dir_b} built {app_b}.",
                "      Those are two different boards, not two builds of one."], True
    if parts_a != parts_b:
        return ["FAIL: the two builds lay out flash differently:",
                f"      {dir_a}: {parts_a}",
                f"      {dir_b}: {parts_b}"], True

    lines, failed = [], False
    for off, name in sorted(parts_a.items(), key=lambda kv: int(kv[0], 16)):
        try:
            with open(os.path.join(dir_a, name), "rb") as f:
                a = f.read()
            with open(os.path.join(dir_b, name), "rb") as f:
                b = f.read()
        except OSError as exc:
            lines.append(f"FAIL: {name}: {exc}")
            failed = True
            continue
        if name != app_a:
            # No ELF hash in these, so nothing is allowed to move.
            if a == b:
                lines.append(f"PASS: {name} at {off} is byte-identical")
            else:
                lines.append(f"FAIL: {name} at {off} differs")
                failed = True
            continue
        got = compare(a, b)
        if isinstance(got, str):
            lines.append(f"FAIL: {name}: {got}")
            failed = True
        elif got[1]:
            lines.append(f"FAIL: {name} at {off}: {len(got[1])} byte(s) differ "
                         f"outside the allowed windows, first at {got[1][0]:#08x}")
            failed = True
        elif not got[0]:
            lines.append(f"PASS: {name} at {off} is byte-identical, "
                         f"{len(a)} bytes")
        else:
            lines.append(f"PASS: {name} at {off}, {len(a)} bytes, {got[0]} "
                         f"differ and all inside the allowed windows")
    if failed:
        lines.append("      These two hosts did not build the same firmware.")
    return lines, failed


# What the release adds after the app: espsecure's ECDSA V2 signature sector,
# and on the SD update image also the post quantum one (tools/pq_sign.py).
# Neither is code the bootloader loads, and neither can be rebuilt without the
# release key, so a rebuild is compared with everything up to them.
SIG_SECTOR = 4096
ECDSA_MAGIC = b"\xe7\x03\x00\x00"
PQ_MAGIC = b"KPQ1"
HEX = set(b"0123456789abcdef")


def stamp_hint(a, b, offending):
    """A line naming the build commits when the only bytes that differ are the
    short commit hash build_release.sh bakes into the image, else None."""
    lo, hi = offending[0], offending[-1] + 1
    if hi - lo != len(offending) or hi - lo > 16:
        return None
    while lo > 0 and a[lo - 1] in HEX and b[lo - 1] in HEX:
        lo -= 1
    while a[hi] in HEX and b[hi] in HEX:
        hi += 1
    ra, rb = a[lo:hi], b[lo:hi]
    if not 7 <= len(ra) <= 12 or a[hi] != 0 or b[hi] != 0:
        return None
    return (f"      The only difference is the build commit stamped into the "
            f"image: the release says {ra.decode()}, your build says "
            f"{rb.decode()}.\n      Check out {ra.decode()} and build again.")


def compare_release(release, build_dir):
    """(lines, failed) for a published image against a release build directory
    of the same board: the merged kiss-signer-VERSION.bin, or the SD update
    kiss-signer-VERSION-update.bin, which is the app alone."""
    got = load_parts(build_dir)
    if isinstance(got, str):
        return [f"FAIL: {got}"], True
    app, parts = got
    try:
        with open(release, "rb") as f:
            rel = f.read()
        blobs = {}
        for off, name in parts.items():
            with open(os.path.join(build_dir, name), "rb") as f:
                blobs[int(off, 16)] = (name, f.read())
    except OSError as exc:
        return [f"FAIL: {exc}"], True

    app_off = next(o for o, (n, _) in blobs.items() if n == app)
    app_len = len(blobs[app_off][1])
    if len(rel) - app_len in (SIG_SECTOR, 3 * SIG_SECTOR) and \
            rel[app_len:app_len + 4] == ECDSA_MAGIC:
        # The SD update image: the app at offset 0 and its signatures.
        blobs = {0: blobs[app_off]}
        app_off = 0
    lines, failed = [], False

    # Every byte of the release up to the signatures is accounted for: each
    # part at its offset, and erased flash (0xFF) between them.
    pos = 0
    for off in sorted(blobs):
        name, mine = blobs[off]
        gap = rel[pos:off]
        if gap.strip(b"\xff"):
            lines.append(f"FAIL: bytes before {name} at {off:#x} are not erased "
                         f"flash")
            failed = True
        theirs = rel[off:off + len(mine)]
        pos = off + len(mine)
        if name != app:
            if theirs == mine:
                lines.append(f"PASS: {name} at {off:#x} is byte-identical")
            else:
                lines.append(f"FAIL: {name} at {off:#x} differs")
                failed = True
            continue
        got = compare(theirs, mine)
        if isinstance(got, str):
            lines.append(f"FAIL: {name}: {got}")
            failed = True
        elif got[1]:
            lines.append(f"FAIL: {name} at {off:#x}: {len(got[1])} byte(s) "
                         f"differ outside the allowed windows, first at "
                         f"{got[1][0]:#08x}")
            hint = stamp_hint(theirs, mine, got[1])
            if hint:
                lines.append(hint)
            failed = True
        else:
            lines.append(f"PASS: {name} at {off:#x}, {len(mine)} bytes, "
                         f"{got[0]} differ and all inside the allowed windows")

    tail = rel[pos:]
    want = [ECDSA_MAGIC] if len(tail) == SIG_SECTOR else \
        [ECDSA_MAGIC, PQ_MAGIC] if len(tail) == 3 * SIG_SECTOR else None
    if want is None or tail[:4] != want[0] or \
            (len(want) > 1 and tail[SIG_SECTOR:SIG_SECTOR + 4] != want[1]):
        lines.append(f"FAIL: the release has {len(tail)} bytes after the app "
                     f"that are not its signatures")
        failed = True
    else:
        lines.append(f"PASS: after the app, {len(tail)} bytes of signature "
                     f"({'ECDSA' if len(want) == 1 else 'ECDSA and SLH-DSA'})")
    if failed:
        lines.append("      This release is not the firmware this directory "
                     "built.")
    return lines, failed


def selftest():
    bad = 0
    cases = 0

    def check(name, got, want):
        nonlocal bad, cases
        ok = got == want
        print("  %-52s %s (%r)" % (name, "ok" if ok else "FAILED", got))
        bad += not ok
        cases += 1

    size = DESC_OFF + 256 + 4096
    base = (bytes(range(256)) * (size // 256 + 1))[:size]

    def poke(blob, off, n=1):
        out = bytearray(blob)
        for i in range(n):
            out[off + i] ^= 0xFF
        return bytes(out)

    ident = compare(base, base)
    check("identical images have nothing to report", ident, (0, []))

    # Each allowed window on its own, because the two at the tail are computed
    # from the first and a check that only knew about one would still pass the
    # pair that actually ships.
    got = compare(base, poke(base, ELF_SHA_OFF, ELF_SHA_LEN))
    check("the ELF hash window is allowed", got, (ELF_SHA_LEN, []))
    got = compare(base, poke(base, size - IMAGE_SHA_LEN, IMAGE_SHA_LEN))
    check("the trailing image sha256 is allowed", got, (IMAGE_SHA_LEN, []))
    got = compare(base, poke(base, size - IMAGE_SHA_LEN - 1))
    check("the image checksum byte is allowed", got, (1, []))

    # The whole point: one byte of code moving must not hide behind them.
    code = DESC_OFF + 256 + 10
    got = compare(base, poke(base, code))
    check("a byte of code is NOT allowed", got, (0, [code]))

    # The byte immediately below the ELF hash, which an off-by-one window eats.
    got = compare(base, poke(base, ELF_SHA_OFF - 1))
    check("the byte below the window is NOT allowed",
          got, (0, [ELF_SHA_OFF - 1]))
    got = compare(base, poke(base, ELF_SHA_OFF + ELF_SHA_LEN))
    check("the byte above the window is NOT allowed",
          got, (0, [ELF_SHA_OFF + ELF_SHA_LEN]))

    got = compare(base, base + b"\x00")
    check("a length difference is reported, not compared",
          isinstance(got, str), True)

    # The per-board form. Built on disk, because what it gets wrong would be
    # the reading of flasher_args.json and the choice of which part gets the
    # windows, and neither shows up in a comparison of two byte strings.
    import shutil
    import tempfile

    def build_dir(app, app_bytes, boot=b"boot" * 64):
        d = tempfile.mkdtemp()
        os.makedirs(os.path.join(d, "bootloader"))
        with open(os.path.join(d, "bootloader", "bootloader.bin"), "wb") as f:
            f.write(boot)
        with open(os.path.join(d, app), "wb") as f:
            f.write(app_bytes)
        with open(os.path.join(d, "flasher_args.json"), "w") as f:
            json.dump({"app": {"offset": "0x20000", "file": app},
                       "flash_files": {"0x2000": "bootloader/bootloader.bin",
                                       "0x20000": app}}, f)
        return d

    made = []
    try:
        a = build_dir("guition_kiss_bringup.bin", base)
        b = build_dir("guition_kiss_bringup.bin",
                      poke(base, ELF_SHA_OFF, ELF_SHA_LEN))
        made += [a, b]
        check("two builds of one board differing in the window",
              compare_dirs(a, b)[1], False)

        c = build_dir("guition_kiss_bringup.bin", base, boot=b"boot" * 63 + b"bopt")
        made.append(c)
        check("a bootloader byte is NOT allowed", compare_dirs(a, c)[1], True)

        # The same bytes under the other board's name: a matching image does
        # not excuse a pair of directories that built two different boards.
        w = build_dir("ws35_kiss_bringup.bin", base)
        made.append(w)
        check("builds of two different boards are refused",
              compare_dirs(a, w)[1], True)

        e = tempfile.mkdtemp()
        made.append(e)
        check("a directory with no flasher_args.json is refused",
              compare_dirs(a, e)[1], True)

        # --release: a published image against a build directory. The merged
        # image is the parts at their offsets with erased flash between them,
        # then the ECDSA sector; the SD update is the app, ECDSA, then SLH-DSA.
        sig = ECDSA_MAGIC + b"\x00" * 1212 + b"\xff" * (SIG_SECTOR - 1216)
        pq = PQ_MAGIC + b"\x11" * (2 * SIG_SECTOR - 4)
        boot = b"boot" * 64
        app_rel = poke(base, ELF_SHA_OFF, ELF_SHA_LEN)

        def merged(app_bytes, gap=b"\xff"):
            out = bytearray(b"\xff" * 0x20000)
            out[0x2000:0x2000 + len(boot)] = boot
            if gap != b"\xff":
                out[0x3000] = gap[0]
            return bytes(out) + app_bytes

        def release(blob):
            fd, path = tempfile.mkstemp()
            os.write(fd, blob)
            os.close(fd)
            made.append(path)
            return path

        def rel_fails(blob):
            return compare_release(release(blob), a)[1]

        check("a merged release of the same build passes",
              rel_fails(merged(app_rel) + sig), False)
        check("an SD update of the same build passes",
              rel_fails(app_rel + sig + pq), False)
        check("a byte of code in the release is NOT allowed",
              rel_fails(merged(poke(app_rel, code)) + sig), True)
        check("a byte of code in the SD update is NOT allowed",
              rel_fails(poke(app_rel, code) + sig + pq), True)
        check("a bootloader byte in the release is NOT allowed",
              rel_fails(merged(app_rel).replace(boot, b"boot" * 63 + b"bopt")
                        + sig), True)
        check("bytes between the parts must be erased flash",
              rel_fails(merged(app_rel, gap=b"\x00") + sig), True)
        check("a release with no signature after the app is refused",
              rel_fails(merged(app_rel)), True)
        check("anything after the signature is refused",
              rel_fails(merged(app_rel) + sig + b"\x00"), True)
        check("a sector after the app that is not a signature is refused",
              rel_fails(merged(app_rel) + b"\x00" * SIG_SECTOR), True)
        check("an SD update whose second signature is not SLH-DSA is refused",
              rel_fails(app_rel + sig + b"\x00" * 2 * SIG_SECTOR), True)

        # The stamp: a build of the wrong commit says which one to build.
        stamped = bytearray(base)
        stamped[0x200:0x209] = b"143cbcd9\x00"
        theirs = bytearray(stamped)
        theirs[0x200:0x208] = b"9f63c65c"
        got = compare(bytes(theirs), bytes(stamped))
        hint = stamp_hint(bytes(theirs), bytes(stamped), got[1]) or ""
        check("a different build commit is named",
              "release says 9f63c65c, your build says 143cbcd9" in hint, True)
        check("a difference in code is not called a stamp",
              stamp_hint(base, poke(base, code), [code]), None)
    finally:
        for d in made:
            shutil.rmtree(d, ignore_errors=True)

    print("repro match selftest: %d cases, %d broken" % (cases, bad))
    return 1 if bad else 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    if len(argv) == 4 and argv[1] == "--build-dirs":
        lines, failed = compare_dirs(argv[2], argv[3])
        for line in lines:
            print(line)
        if failed:
            return 1
        print(f"PASS: {argv[2]} and {argv[3]} built the same firmware.")
        return 0
    if len(argv) == 4 and argv[1] == "--release":
        lines, failed = compare_release(argv[2], argv[3])
        for line in lines:
            print(line)
        if failed:
            return 1
        print(f"PASS: {argv[2]} is the firmware {argv[3]} built, "
              f"plus its signatures.")
        return 0
    if len(argv) != 3:
        print(__doc__.strip())
        return 2
    with open(argv[1], "rb") as f:
        a = f.read()
    with open(argv[2], "rb") as f:
        b = f.read()

    got = compare(a, b)
    if isinstance(got, str):
        print(f"FAIL: {got}")
        return 1
    allowed, offending = got

    if offending:
        print(f"FAIL: {len(offending)} byte(s) differ OUTSIDE the windows that "
              f"are allowed to.")
        for off in offending[:16]:
            print(f"      {off:#08x}: {a[off]:#04x} vs {b[off]:#04x}")
        if len(offending) > 16:
            print(f"      ... and {len(offending) - 16} more")
        print("      These two hosts did not build the same firmware.")
        return 1

    print(f"PASS: {len(a)} bytes compared, {allowed} differ and all of them "
          f"are inside app_elf_sha256 and the two checksums it feeds.")
    print("      Every instruction and every data byte is identical.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
