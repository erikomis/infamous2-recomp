#!/usr/bin/env python3
"""Compile inFAMOUS 2's SPU job modules a second time as regions, and hook them in.

Run with Python 3.10+ and --toolkit /path/to/ps3recomp-fork, after the job
modules are lifted (spu/jobmods/*.bin -> spu/<module>/spu_recomp.c).

The toolkit's spu_regions.py compiles every function it can of a lifted image
again as one C function with the SPU registers in C locals and single
precision done by the host under round toward zero (runtime/spu/spu_region.h).
Each lifted function that has a region starts with a call to its hook, which
runs the region and returns 1, or returns 0 when it cannot (PS3_SPU_REGIONS=0,
PS3_SPU_REGIONS_SKIP/ONLY/FUNCS, no host frame to return to, different
constants in local store) and the lifted code runs as before.

Images: the job modules only. Not the relocatable modules (lifted at LS 0 for
any load address, which regions do not handle), not the data modules, and not
the task or policy images (left to the lifted code for now; the inFAMOUS 1
port has a stall under suspicion there).

The extra entries and the instruction guards of rebuild.py (JOBMOD_EXTRA,
JOBMOD_GUARD) are read from it: a function that runs a guarded instruction
stays on the lifted code, which has the guard.

--restore puts back the spu_recomp.c of every hooked module from the backup
directory and deletes its spu_regions.c/json.
"""
import argparse
import ast
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys

# Modules whose regions are wrong, left to the lifted code. e6fe749031f8: with
# its regions the whole scene goes dark (lighting) and fps falls from ~16.5 to
# ~9 on the tablet (bisected 2026-12-19 with PS3_SPU_REGIONS_ONLY; still so
# after the per-hook constant checks and the fall-through live-out fix).
SKIP_MODULES = ("e6fe749031f8",)


def rebuild_consts(path):
    """JOBMOD_EXTRA and JOBMOD_GUARD from rebuild.py, without running it."""
    extra, guard = {}, {}
    for node in ast.parse(path.read_text()).body:
        if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            name = node.targets[0].id
            if name == "JOBMOD_EXTRA":
                for mod, addrs in ast.literal_eval(node.value):
                    extra.setdefault(mod, set()).update(int(x, 0) for x in addrs)
            elif name == "JOBMOD_GUARD":
                for mod, guards in ast.literal_eval(node.value):
                    guard.setdefault(mod, set()).update(g[0] for g in guards)
    return extra, guard


def hook(srcc, prefix, report):
    """Make each lifted function that has a region start with its hook. Idempotent."""
    src = srcc.read_text()
    funcs = json.loads(report.read_text())["functions"]
    n = 0
    for a in funcs:
        addr = int(a, 16)
        fn = f"{prefix}region_hook_{a}"
        head = f"void {prefix}spu_func_{addr:08X}(spu_context* ctx) {{\n"
        call = f"        if ({fn}(ctx)) return;   /* spu_regions.py */\n"
        i = src.find(head)
        if i < 0:
            continue                      # a region with no lifted function of its own: reached from regions only
        if src.startswith(call, i + len(head)):
            n += 1
            continue
        proto = f"int {fn}(spu_context* ctx);\n"
        src = src[:i] + proto + head + call + src[i + len(head):]
        n += 1
    srcc.write_text(src)
    return n


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--toolkit", required=True, type=Path)
    ap.add_argument("--backup", required=True, type=Path, help="where the unhooked spu_recomp.c files go")
    ap.add_argument("--only", default="", help="comma-separated module-name substrings")
    ap.add_argument("--restore", action="store_true")
    a = ap.parse_args()
    toolkit = a.toolkit.resolve()
    root = Path(__file__).resolve().parents[1]
    spu = root / "spu"
    only = [s for s in a.only.split(",") if s]

    if a.restore:
        for b in sorted(a.backup.glob("*/spu_recomp.c")):
            name = b.parent.name
            shutil.copy2(b, spu / name / "spu_recomp.c")
            for f in ("spu_regions.c", "spu_regions.json"):
                (spu / name / f).unlink(missing_ok=True)
            print(f"{name}: restored")
        return

    extra, guard = rebuild_consts(root / "tools" / "rebuild.py")
    sys.path.insert(0, str(toolkit / "tools"))
    import lift_jobmods as lj                       # noqa: E402

    total = 0
    for b in sorted((spu / "jobmods").glob("jobmod_*.bin")):
        name = b.stem
        outdir = spu / name
        srcc = outdir / "spu_recomp.c"
        if not srcc.exists() or (only and not any(s in name for s in only)):
            continue
        if any(s in name for s in SKIP_MODULES):
            print(f"{name}: skipped (SKIP_MODULES)")
            continue
        bak = a.backup / name / "spu_recomp.c"
        if not bak.exists():
            if "/* spu_regions.py */" in srcc.read_text():
                raise SystemExit(f"{name}: already hooked and no backup in {a.backup}")
            bak.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(srcc, bak)
        raw = b.read_bytes()
        base = lj.BASE
        entry = base + struct.unpack_from(">I", raw, 0x10)[0]
        elf = outdir / "spu_regions.elf"
        elf.write_bytes(lj.wrap(raw, base=base, entry=entry))
        ex = {base + 0x30} | set(lj.manual_link_targets(raw)) | set(lj.switch_table_targets(raw)) | extra.get(name, set())
        out, rep = outdir / "spu_regions.c", outdir / "spu_regions.json"
        cmd = [sys.executable, str(toolkit / "tools/spu_regions.py"), str(elf), "--symbol-prefix", name + "_",
               "--output", str(out), "--report", str(rep), "--all-calls",
               "--extra-funcs", ",".join("%x" % x for x in sorted(ex))]
        if guard.get(name):
            cmd += ["--skip-at", ",".join("%x" % x for x in sorted(guard[name]))]
        try:
            r = subprocess.run(cmd, capture_output=True, text=True)
        finally:
            elf.unlink()
        if r.returncode != 0:
            sys.stderr.write(r.stdout + r.stderr)
            raise SystemExit(f"spu_regions.py failed for {name}")
        head = r.stdout.splitlines()[0] if r.stdout else ""
        n = hook(srcc, name + "_", rep)
        total += n
        print(f"{name}: {head.split(': ', 1)[-1]}; {n} hooks")
    print(f"total: {total} hooks")


if __name__ == "__main__":
    main()
