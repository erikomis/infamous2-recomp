#!/usr/bin/env python3
"""Write a tar of the named paths (relative to a base directory) to stdout,
with every entry owner-writable. The disc image's directories are r-x, and the
device's tar keeps that mode, so it could not create anything inside them.

    tar_stream.py <base> <path> [<path> ...]
"""
import os
import sys
import tarfile


def main() -> int:
    base, paths = sys.argv[1], sys.argv[2:]
    if not paths:
        print("usage: tar_stream.py <base> <path>...", file=sys.stderr)
        return 2

    def fix(ti: tarfile.TarInfo) -> tarfile.TarInfo:
        ti.mode |= 0o700 if ti.isdir() else 0o600
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ""
        return ti

    with tarfile.open(fileobj=sys.stdout.buffer, mode="w|", format=tarfile.GNU_FORMAT,
                      bufsize=1 << 20) as t:
        for p in paths:
            t.add(os.path.join(base, p), arcname=p, filter=fix)
    return 0


if __name__ == "__main__":
    sys.exit(main())
