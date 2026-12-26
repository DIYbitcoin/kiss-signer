#!/usr/bin/env python3
"""One clang command line, compiled a file at a time on every core, with the
objects kept between runs.

Every sim build hands clang its whole source list in one command, so clang
compiled 463 LVGL files and the libwally amalgamation on one core, from
scratch, in every build script, for every board: about 30 full compiles of
the same code per full check, most of its 25 minutes (2026-12-05). This takes
the same command line and does what clang did, a file at a time:

    python3 sim/kcc.py clang <the same arguments> -o out

  * each .c is compiled with the same flags, on every core (KISS_CC_JOBS);
  * an object is reused when the compiler, the flags that change code or
    warnings, and the file AFTER the preprocessor are the same as last time.
    That last part is what makes it safe: every header, every -D and every
    path a file pulls in is inside its preprocessed text, so a changed header
    or define is a different key and a fresh compile, never a stale object;
  * the objects are linked into the same output, in the same order.

A hit prints nothing, so a warning shows once, on the compile that made the
object; -Werror is part of the key, so a -Werror build never reuses an object
made without it. KISS_CC_CACHE=0 runs the original single clang command,
untouched. Objects live in KISS_CC_DIR (default ~/.cache/kiss-cc); one not
used for 14 days is deleted.
"""
import concurrent.futures as cf
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import time

SALT = b"kiss-cc 1"            # bump to throw every cached object away
LINK_ONLY = ("-l", "-L", "-Wl,")
LINK_TOO = ("-fsanitize", "-fno-sanitize", "-pthread", "-m32", "--target", "-static")
NOT_IN_KEY = ("-I", "-D", "-U")  # preprocessor only: their effect is in the text


def plain(argv):
    os.execvp(argv[0], argv)


def split(args):
    """(compile flags, sources, link flags, output) or None if not ours."""
    flags, srcs, links, out = [], [], [], None
    i = 0
    while i < len(args):
        a = args[i]
        if a == "-o" and i + 1 < len(args):
            out = args[i + 1]
            i += 2
            continue
        if a in ("-c", "-E", "-S", "-M", "-MM") or a.startswith("-x"):
            return None          # not a compile-and-link line
        if a.endswith(".c") and not a.startswith("-") and os.path.isfile(a):
            srcs.append(a)
        elif a.startswith(LINK_ONLY):
            links.append(a)
        else:
            flags.append(a)
            if a.startswith(LINK_TOO):
                links.append(a)
        i += 1
    if not out or not srcs:
        return None
    return flags, srcs, links, out


def compiler_id(cc):
    path = shutil.which(cc) or cc
    v = subprocess.run([cc, "--version"], capture_output=True).stdout
    return path.encode() + b"\0" + v


def prune(cache):
    stamp = os.path.join(cache, ".pruned")
    try:
        if time.time() - os.path.getmtime(stamp) < 86400:
            return
    except OSError:
        pass
    old = time.time() - 14 * 86400
    for d, _, files in os.walk(cache):
        for f in files:
            p = os.path.join(d, f)
            try:
                if f.endswith(".o") and os.path.getmtime(p) < old:
                    os.unlink(p)
            except OSError:
                pass
    open(stamp, "w").close()


def main():
    argv = sys.argv[1:]
    if not argv:
        sys.exit("usage: kcc.py clang <args>")
    if os.environ.get("KISS_CC_CACHE", "1") == "0":
        plain(argv)
    cc, parts = argv[0], split(argv[1:])
    if parts is None:
        plain(argv)
    flags, srcs, links, out = parts

    cache = os.path.expanduser(os.environ.get("KISS_CC_DIR", "~/.cache/kiss-cc"))
    os.makedirs(cache, exist_ok=True)
    prune(cache)
    base = hashlib.sha256(SALT + b"\0" + compiler_id(cc))
    for f in flags:
        if not f.startswith(NOT_IN_KEY):
            base.update(f.encode() + b"\0")

    def build(src):
        pre = subprocess.run([cc, *flags, "-E", src], capture_output=True)
        obj = None
        if pre.returncode == 0:
            h = base.copy()
            h.update(pre.stdout)
            key = h.hexdigest()
            obj = os.path.join(cache, key[:2], key + ".o")
            if os.path.exists(obj):
                os.utime(obj)
                return 0, b"", obj
            os.makedirs(os.path.dirname(obj), exist_ok=True)
        # A miss, or a file the preprocessor refused: compile it the way the
        # single command would have, so its errors read the same.
        fd, tmp = tempfile.mkstemp(suffix=".o", dir=os.path.dirname(obj) if obj else None)
        os.close(fd)
        r = subprocess.run([cc, *flags, "-c", src, "-o", tmp], capture_output=True)
        if r.returncode != 0 or obj is None:
            if r.returncode == 0:
                return 0, r.stderr, tmp      # compiled, uncacheable: link it
            if os.path.exists(tmp):          # clang removes it on an error
                os.unlink(tmp)
            return r.returncode, r.stderr, None
        os.replace(tmp, obj)
        return 0, r.stderr, obj

    jobs = int(os.environ.get("KISS_CC_JOBS", os.cpu_count() or 4))
    with cf.ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(build, srcs))
    rc = 0
    for code, err, _ in results:
        sys.stderr.buffer.write(err)
        rc = rc or code
    sys.stderr.flush()
    if rc:
        sys.exit(rc)
    objs = [o for _, _, o in results]
    # sanitizer flags first, as on the compile; libraries after the objects
    first = [l for l in links if l.startswith(LINK_TOO)]
    libs = [l for l in links if not l.startswith(LINK_TOO)]
    r = subprocess.run([cc, *first, *objs, *libs, "-o", out])
    for _, _, o in results:          # an uncacheable object was a temp file
        if not o.startswith(cache):
            os.unlink(o)
    sys.exit(r.returncode)


if __name__ == "__main__":
    main()
