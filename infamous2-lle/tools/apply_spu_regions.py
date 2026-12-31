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

NATIVE: region functions that host code stands in for (spu_hle_cull.c, spu_native_hook.c). The
region keeps its body under the name <region>_lifted and the region's own name
becomes a call of the host function, which gets the region as its fallback. So
every caller, the other regions and the hook alike, reaches the host code.
--native-only does just that step on the spu_regions.c that are there (no
toolkit needed); it is idempotent.
"""
import argparse
import ast
import hashlib
import json
import re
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


# Host code for whole region functions. "code": (lo, hi, sha1) of the image bytes the host code was written from;
# a module whose bytes differ keeps its regions.
NATIVE = {
    "jobmod_867e5d2348b3_e2898": {
        "code": ((0x4030, 0x41C8, "fbd29bff6d4e381415f494fff6c8621aaebee942"),      # the visibility test
                 (0x6220, 0x6500, "3ad8f7f9bffc3a0b2922aff6e15d00c9d04f66b7"),      # box against the plane tree
                 (0x6650, 0x6820, "4cf3f5bd646bce114d61e20dead6504541796c0f"),      # box through a matrix; box unpack
                 (0x6B60, 0x6B80, "51e584e0184c0a05c8a80ef9c8099c3f24181352"),      # two shuffle patterns
                 (0x4000, 0x6D60, "867e5d2348b37c5d51c3ad041411b0d7fc9f4996")),     # the whole image: the walker (spu_native_j210.c)
        "funcs": {0x4030: "inf2_spu_hle_cull_4030", 0x66F8: "inf2_spu_hle_cull_66f8", 0x4358: "inf2_spu_native_j210_4358"},
    },
    # the render-list builder, whole job (spu_native_j204.c through spu_native_hook.c): written from this image
    "jobmod_3af9ed8fe0d4_e14ff0": {
        "code": ((0x4000, 0x19B80, "3af9ed8fe0d4acff205fd65c400cb7ac2e820a3c"),),
        "funcs": {0x12C60: "inf2_spu_native_j204_12c60"},
    },
    # Edge geometry vertex decompress (0x4448), output format 1 compress (0x99E8),
    # and compressed index decompress (0xC7B8) in native AArch64 NEON (spu_native_edge.c)
    "jobmod_d0d15ec83992_ea2a0": {
        "code": ((0x4448, 0x4F00, "413377bb39d48d18a413df00214606d1f5810177"),
                 (0x99E8, 0x9C00, "a5ec1c1bb9b92d2a3c98dbd629266c063de1e30c"),
                 (0xC7B8, 0xCF00, "bd467c51032816735b3edf5311858bcf68149995")),
        "funcs": {
            0x04448: "inf2_spu_native_edge_04448",
            0x099E8: "inf2_spu_native_edge_099e8",
            0x0C7B8: "inf2_spu_native_edge_0c7b8",
        },
        # 0x99E8 is a chunk of the function at 0x9780 that goes on at 0x98B0 (see RESUME below)
        "resume": {0x099E8: 0x098B0},
    },
    # Immediate-mode BSP polygon clipper (Render4, 0x68D8) in native AArch64 NEON (spu_native_j220.c)
    "jobmod_9cb47b0cc0eb_e60c0": {
        "code": ((0x4A88, 0x4C00, "80825077f271c4d46215440d27222e8af7e418e8"),
                 (0x5A98, 0x6B00, "21f98c87393dfe242d86cbc9560895bb8ed3cfb0")),
        "funcs": {0x068D8: "inf2_spu_native_j220_068d8"},
    },
    # the animation job's pose blend (spu_native_j218.c, region code): written from this function
    "jobmod_ab654d30fd90_efe70": {
        "code": ((0x16320, 0x16A30, "e7aa49def7e10490eba693c9e02e2accfc110f36"),),
        "funcs": {0x16320: "inf2_spu_native_j218_16320"},
    },
}
NATIVE_BASE = 0x4000            # lift_jobmods.BASE


# RESUME ("resume": {entry: label} in a NATIVE spec): the host function does only the part of the region from its
# entry to the label, and the region goes on from the label. The region's body gets a fourth argument `mode`:
#   0  the region as it is (the host function declined);
#   1  start at the label: the host function did the part before it. Every local of the region the prologue does
#      not load gets its register from the context, which is what the lifted code at the label would read after a
#      drain there (the host function leaves the registers it does not model as they were);
#   2  the region as it is, and at the label inf2_spu_native_resume_check(ctx, ls, entry) first (the live compare
#      of PS3_SPU_NATIVE_EDGE=2: the host function ran on a copy, the region's part is compared there).
# The host function gets the body as `uint32_t (*lifted)(spu_context*, uint8_t*, uint32_t, int mode)`.
def _resume_body(fn, body, entry, label):
    """The region body of `fn` with RESUME's mode argument (see above)."""
    args = "(spu_context* ctx, uint8_t* ls, uint32_t csr)"
    m = re.search(r"\{\n((?:    V [^\n]*;\n)*)((?:    uint32_t s[^\n]*;\n)?)((?:    [rs]\d+ = [^\n]*;\n)*)"
                  r"    \(void\)csr; \(void\)ls;\n", body)
    if not m:
        raise SystemExit(f"{fn}: RESUME: prologue not recognised")
    decl = re.findall(r"\br(\d+)\b", m.group(1))
    sdecl = re.findall(r"\bs(\d+)\b", m.group(2))
    loaded = set(re.findall(r"^    r(\d+) = ", m.group(3), re.M))
    sloaded = set(re.findall(r"^    s(\d+) = ", m.group(3), re.M))
    lab = f"L_{label:05X}: SPR_BLOCK(0x{label:05X});\n  {{\n"
    if body.count(lab) != 1:
        raise SystemExit(f"{fn}: RESUME: no single label 0x{label:X}")
    skip = ("    if (mode == 1) {   /* apply_spu_regions.py (RESUME): the host function did the part before "
            f"0x{label:05X} */\n"
            + "".join(f"        r{r} = spr_v(ctx->gpr[{r}]);\n" for r in decl if r not in loaded)
            + "".join(f"        s{r} = ctx->gpr[{r}]._u32[0];\n" for r in sdecl if r not in sloaded)
            + f"        goto L_{label:05X};\n    }}\n")
    head = f"static uint32_t {fn}{args}\n{{"
    body = body.replace(head, f"static uint32_t {fn}_lifted(spu_context* ctx, uint8_t* ls, uint32_t csr, int mode)\n{{", 1)
    body = body.replace("    (void)csr; (void)ls;\n", "    (void)csr; (void)ls;\n" + skip, 1)
    body = body.replace(lab, lab + f"    if (SPR_UNLIKELY(mode == 2)) inf2_spu_native_resume_check(ctx, ls, 0x{entry:05X}u);\n", 1)
    return body


def _unwrap(src, fn, sym):
    """Take an earlier plain NATIVE wrapper of fn out again (the function became a RESUME entry)."""
    args = "(spu_context* ctx, uint8_t* ls, uint32_t csr)"
    wrap = (f"/* apply_spu_regions.py (NATIVE): host code for this function; the region below is its fallback */\n"
            f"uint32_t {sym}(spu_context* ctx, uint8_t* ls, uint32_t csr, uint32_t (*lifted)(spu_context*, uint8_t*, uint32_t));\n"
            f"static uint32_t {fn}_lifted{args};\n"
            f"static uint32_t {fn}{args}\n{{\n    return {sym}(ctx, ls, csr, {fn}_lifted);\n}}\n"
            f"static uint32_t {fn}_lifted{args}\n{{")
    if src.count(wrap) != 1:
        raise SystemExit(f"{fn}: an earlier NATIVE wrapper that is not the expected text")
    return src.replace(wrap, f"static uint32_t {fn}{args}\n{{")


def native(regc, name, raw):
    """Put the host functions of NATIVE[name] in front of their regions. Returns how many are in place."""
    spec = NATIVE.get(name)
    if not spec or not regc.exists():
        return 0
    for lo, hi, sha in spec["code"]:
        if hashlib.sha1(raw[lo - NATIVE_BASE:hi - NATIVE_BASE]).hexdigest() != sha:
            print(f"{name}: code at 0x{lo:X} is not what the host code was written from; regions kept")
            return 0
    src = regc.read_text()
    n = 0
    resume = spec.get("resume", {})
    for addr, sym in sorted(spec["funcs"].items()):
        fn = f"{name}_region_{addr:05X}"
        args = "(spu_context* ctx, uint8_t* ls, uint32_t csr)"
        if addr in resume:
            margs = "(spu_context* ctx, uint8_t* ls, uint32_t csr, int mode)"
            if f"static uint32_t {fn}_lifted{margs}\n{{" in src:
                n += 1
                continue
            if f"static uint32_t {fn}_lifted{args}\n{{" in src:
                src = _unwrap(src, fn, sym)
            head = f"static uint32_t {fn}{args}\n{{"
            if src.count(head) != 1:
                raise SystemExit(f"{name}: no single region for 0x{addr:X} to put {sym} in front of")
            i = src.find(head)
            e = src.index("\n}\n", i) + 3
            wrap = (f"/* apply_spu_regions.py (NATIVE, RESUME at 0x{resume[addr]:05X}): host code for the part of this "
                    f"function before the label; the region below is its fallback and goes on from the label */\n"
                    f"uint32_t {sym}(spu_context* ctx, uint8_t* ls, uint32_t csr, "
                    f"uint32_t (*lifted)(spu_context*, uint8_t*, uint32_t, int));\n"
                    f"void inf2_spu_native_resume_check(spu_context* ctx, uint8_t* ls, uint32_t entry);\n"
                    f"static uint32_t {fn}_lifted{margs};\n"
                    f"static uint32_t {fn}{args}\n{{\n    return {sym}(ctx, ls, csr, {fn}_lifted);\n}}\n")
            src = src[:i] + wrap + _resume_body(fn, src[i:e], addr, resume[addr]) + src[e:]
            n += 1
            continue
        if f"static uint32_t {fn}_lifted{args}\n{{" in src:
            n += 1
            continue
        head = f"static uint32_t {fn}{args}\n{{"
        i = src.find(head)
        if i < 0:
            raise SystemExit(f"{name}: no region for 0x{addr:X} to put {sym} in front of")
        wrap = (f"/* apply_spu_regions.py (NATIVE): host code for this function; the region below is its fallback */\n"
                f"uint32_t {sym}(spu_context* ctx, uint8_t* ls, uint32_t csr, uint32_t (*lifted)(spu_context*, uint8_t*, uint32_t));\n"
                f"static uint32_t {fn}_lifted{args};\n"
                f"static uint32_t {fn}{args}\n{{\n    return {sym}(ctx, ls, csr, {fn}_lifted);\n}}\n"
                f"static uint32_t {fn}_lifted{args}\n{{")
        src = src[:i] + wrap + src[i + len(head):]
        n += 1
    regc.write_text(src)
    return n

# Function starts of the toolkit's detector that are none. Its jump-table guess (find_spu_functions.py,
# collect_jump_table_targets) tries every `ila` whose value is a code address as a table and reads what is there as
# offsets from it. In the Edge geometry job `ila $r0, 0x63F0` is a return address, the "table" is instructions, and
# (0x63F0 + word) & 0x3FFFF lands six times in code: once in the culling's vertex transform, five times in
# edgeGeomSkinVertexes, two of them inside the four-weight blend loop. A start is an entry, so the loop was three
# region functions tail-calling each other twice an iteration with the registers through the context. With
# spu_regions.py --not-entries the function is one region again. (A real pointer to one of them would still work:
# the lifted function is there and a region's indirect branch falls back to it.)
REGION_NOT_ENTRIES = {
    "jobmod_d0d15ec83992_ea2a0": (0xA580, 0xD6C0, 0xD6EC, 0xD790, 0xD808, 0xD8A8),
}
# The stages of the Edge geometry job that spu_hle_edge.c switches and checks (PS3_SPU_HLE_EDGE): function -> stage
# (0 skinning, 1 triangle culling, 2 the culling's vertex transform).
EDGE_STAGES = {
    "jobmod_d0d15ec83992_ea2a0": {0xD0A8: 0, 0xA798: 1, 0xA3C8: 2},
}


def edge_stages(regc, report, name):
    """Each stage's region keeps its body as <region>_body; the region's name becomes a call of ps3_spu_hle_edge,
    which gets the body and the lifted function. So every caller reaches the switch. Idempotent."""
    spec = EDGE_STAGES.get(name)
    if not spec or not regc.exists():
        return 0
    src = regc.read_text()
    funcs = json.loads(report.read_text())["functions"]
    args = "(spu_context* ctx, uint8_t* ls, uint32_t csr)"
    n = 0
    for addr, stage in sorted(spec.items()):
        fn = f"{name}_region_{addr:05X}"
        lifted = f"{name}_spu_func_{addr:08X}"
        if f"static uint32_t {fn}_body{args}\n{{" in src:
            n += 1
            continue
        head = f"static uint32_t {fn}{args}\n{{"
        i = src.find(head)
        if i < 0:
            print(f"{name}: no region for 0x{addr:X}: stage {stage} stays as it is")
            continue
        # the registers the region leaves for its callers, all four lanes: what the checker compares
        live = sum(1 << int(r) for r, lanes in funcs[f"{addr:05X}"]["live_out"].items() if lanes == 15)
        wrap = (f"/* apply_spu_regions.py: stage {stage} of the Edge geometry job (spu_hle_edge.c) */\n"
                f"uint32_t ps3_spu_hle_edge(spu_context* ctx, uint8_t* ls, uint32_t csr, uint32_t (*region)(spu_context*, uint8_t*, uint32_t),\n"
                f"                          void (*lifted)(spu_context*), int stage, uint64_t live_lo, uint64_t live_hi);\n"
                f"void {lifted}(spu_context* ctx);\n"
                f"static uint32_t {fn}_body{args};\n"
                f"static uint32_t {fn}{args}\n{{\n    return ps3_spu_hle_edge(ctx, ls, csr, {fn}_body, {lifted}, {stage}, 0x{live & (2**64 - 1):016X}ull, 0x{live >> 64:016X}ull);\n}}\n"
                f"static uint32_t {fn}_body{args}\n{{")
        src = src[:i] + wrap + src[i + len(head):]
        n += 1
    regc.write_text(src)
    return n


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
                    guard.setdefault(mod, {}).update({g[0]: g[2] for g in guards})
    return extra, guard


def hook(srcc, prefix, report):
    """Make each lifted function that has a region start with its hook. Idempotent."""
    src = srcc.read_text()
    funcs = json.loads(report.read_text())["functions"]
    # hooks of regions that are no longer there (a function that became part of another): out
    def stale(m):
        return "" if m.group(1) not in funcs else m.group(0)
    src = re.sub(r"int %sregion_hook_([0-9A-F]+)\(spu_context\* ctx\);\n" % re.escape(prefix), stale, src)
    src = re.sub(r"        if \(%sregion_hook_([0-9A-F]+)\(ctx\)\) return;   /\* spu_regions.py \*/\n" % re.escape(prefix), stale, src)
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
    ap.add_argument("--toolkit", type=Path)
    ap.add_argument("--backup", type=Path, help="where the unhooked spu_recomp.c files go")
    ap.add_argument("--native-only", action="store_true", help="only put the NATIVE host functions into the spu_regions.c that exist")
    ap.add_argument("--only", default="", help="comma-separated module-name substrings")
    ap.add_argument("--restore", action="store_true")
    a = ap.parse_args()
    root = Path(__file__).resolve().parents[1]
    spu = root / "spu"
    only = [s for s in a.only.split(",") if s]

    if a.native_only:
        for name in sorted(NATIVE):
            b = spu / "jobmods" / (name + ".bin")
            if b.exists() and not (only and not any(s in name for s in only)):
                print(f"{name}: {native(spu / name / 'spu_regions.c', name, b.read_bytes())} host function(s)")
        return
    if not a.toolkit or not a.backup:
        ap.error("--toolkit and --backup are required")
    toolkit = a.toolkit.resolve()

    if a.restore:
        for b in sorted(a.backup.glob("*/spu_recomp.c")):
            name = b.parent.name
            shutil.copy2(b, spu / name / "spu_recomp.c")
            for f in ("spu_regions.c", "spu_regions.json"):
                (spu / name / f).unlink(missing_ok=True)
            print(f"{name}: restored")
        return

    extra, guard = rebuild_consts(root / "tools" / "rebuild.py")
    # a toolkit whose spu_regions.py compiles a guarded branch (--insn-guard) and takes --not-entries
    new_opts = "--not-entries" in (toolkit / "tools/spu_regions.py").read_text()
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
        g = guard.get(name, {})
        # a plain predicate guards a conditional branch: compiled into the region. Other forms (":ret") and an older
        # toolkit: the function stays on the lifted code, which has the guard
        inl = {x: p for x, p in g.items() if new_opts and ":" not in p}
        if inl:
            cmd += ["--insn-guard", ",".join("%x=%s" % kv for kv in sorted(inl.items()))]
        if set(g) - set(inl):
            cmd += ["--skip-at", ",".join("%x" % x for x in sorted(set(g) - set(inl)))]
        if new_opts and REGION_NOT_ENTRIES.get(name):
            cmd += ["--not-entries", ",".join("%x" % x for x in REGION_NOT_ENTRIES[name])]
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
        st = edge_stages(out, rep, name) if new_opts else 0
        if st:
            head += f"; {st} Edge stages"
        nat = native(out, name, raw)
        print(f"{name}: {head.split(': ', 1)[-1]}; {n} hooks" + (f"; {nat} host function(s)" if nat else ""))
    print(f"total: {total} hooks")


if __name__ == "__main__":
    main()
