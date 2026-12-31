#!/usr/bin/env python3
"""Keep the mtimes of the lifted sources that liftopt.sh rewrites in place.

liftopt.sh apply transforms recompiled/, lle/, spu/ and lle_spu/ in place
before the Android compile and revert puts the plain text back after it.
Both rewrite every file, so every file gets a new mtime and ninja recompiles
all ~120 lifted translation units on every build, even when nothing in them
changed (10-20 min idle, hours on a loaded machine).

Three steps, all keyed on content, so a stale object can never be kept:

  save-plain R     before apply: record each plain file's mtime
  keep-applied R   after apply: a file whose transformed text has the same
                   md5 as after the LAST apply gets that apply's mtime back
                   (its object was built from exactly this text, or later);
                   any other file keeps its new mtime and the cache records it
  restore-plain R  after a revert whose md5 check passed: give each plain
                   file the mtime it had before apply (the Mac build's
                   objects see unchanged inputs)

The cache holds only the last apply's state. If an apply has text Y after a
build of text X, Y differs from the cached X: new mtime, recompile; the cache
now says Y. A later apply with X again differs from Y: new mtime again. So a
kept mtime always belongs to the text the newest build saw.

Files live in R/build/liftopt_mtimes/ (untracked). Missing or unreadable
records just mean no mtime is kept: the old behaviour.
"""
import hashlib
import json
import os
import sys

DIRS = ("recompiled", "lle", "spu", "lle_spu")


def files(root):
    for d in DIRS:
        top = os.path.join(root, d)
        for dp, dn, fn in os.walk(top):
            dn.sort()
            for f in sorted(fn):
                p = os.path.join(dp, f)
                if os.path.isfile(p) and not os.path.islink(p):
                    yield os.path.relpath(p, root)


def md5(p):
    h = hashlib.md5()
    with open(p, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load(p):
    try:
        with open(p) as fh:
            return json.load(fh)
    except (OSError, ValueError):
        return {}


def save(p, obj):
    tmp = p + ".tmp"
    with open(tmp, "w") as fh:
        json.dump(obj, fh)
    os.replace(tmp, p)


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("save-plain", "keep-applied", "restore-plain"):
        print("usage: mtime_keep.py save-plain|keep-applied|restore-plain R", file=sys.stderr)
        return 2
    mode, root = sys.argv[1], os.path.abspath(sys.argv[2])
    store = os.path.join(root, "build", "liftopt_mtimes")
    os.makedirs(store, exist_ok=True)
    plain_p = os.path.join(store, "plain.json")
    applied_p = os.path.join(store, "applied.json")

    if mode == "save-plain":
        rec = {}
        for rel in files(root):
            st = os.stat(os.path.join(root, rel))
            rec[rel] = [st.st_mtime_ns, st.st_size]
        save(plain_p, rec)
        print(f"mtime_keep: recorded {len(rec)} plain mtimes")
        return 0

    if mode == "keep-applied":
        cache = load(applied_p)
        new, kept, changed = {}, 0, 0
        for rel in files(root):
            p = os.path.join(root, rel)
            h = md5(p)
            old = cache.get(rel)
            if old and old[0] == h:
                os.utime(p, ns=(old[1], old[1]))
                new[rel] = old
                kept += 1
            else:
                m = os.stat(p).st_mtime_ns
                new[rel] = [h, m]
                changed += 1
        save(applied_p, new)
        print(f"mtime_keep: {kept} transformed files kept their mtime, {changed} new or changed")
        return 0

    # restore-plain: only called after revert's md5 check passed
    rec = load(plain_p)
    done = 0
    for rel in files(root):
        r = rec.get(rel)
        p = os.path.join(root, rel)
        if r and os.stat(p).st_size == r[1]:
            os.utime(p, ns=(r[0], r[0]))
            done += 1
    try:
        os.remove(plain_p)
    except OSError:
        pass
    print(f"mtime_keep: {done} plain files got their mtime back")
    return 0


if __name__ == "__main__":
    sys.exit(main())
