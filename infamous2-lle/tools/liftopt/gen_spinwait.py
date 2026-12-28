#!/usr/bin/env python3
"""gen_spinwait.py apply|revert|check|status <infamous2-lle dir>     (run with python3 -I)

The last Android liftopt pass (android/liftopt.sh): puts job_spin_wait.c's two calls into the main PPU thread's
two busy-waits on SPU jobs, in the GENERATED lifted sources (recompiled/, untracked, so not a git patch).

  loop 0, func_0032E030 (the job scheduler's scan):
      inf2_spin_done(0);   right after  loc_0032E7F0:   (an entry's job is done: done[i] = 1 follows)
      inf2_spin_pass(0);   right before the restart, the first statement after the branch that leaves the loop
                           when nothing is pending (ctx->gpr[29] = ctx->gpr[28] | ctx->gpr[28];, guest 0x0032E6D4)
  loop 1, func_0029A8EC (the task loop):
      inf2_spin_done(1);   right after  loc_0029A9B4:   (a task is ready and is taken)
      { inf2_spin_pass(1); goto loc_0029A948; }   in place of the `goto loc_0029A948;` of the branch after
                           loc_0029AB38 that starts the next pass (only taken while tasks are pending)

Neither call takes the context or writes guest memory (job_spin_wait.c), so the lifted code computes exactly what
it computed before; the calls can only make a pass run later. A function whose text does not have exactly the
expected shape is left alone with a warning (the pass is an optimisation; nothing else depends on it).

Runs AFTER every other pass and is reverted FIRST: it reads their output (the liftopt cr pass rewrites the
compares around the insertion points). Revert restores the touched files byte for byte from the copies apply
keeps in .spinwait_orig/ (and checks their md5).
"""
import hashlib
import os
import re
import shutil
import sys

ORIG = '.spinwait_orig'
DECL = 'extern "C" void inf2_spin_done(int); extern "C" void inf2_spin_pass(int); /* gen_spinwait.py */\n'


def md5(path):
    with open(path, 'rb') as f:
        return hashlib.md5(f.read()).hexdigest()


def find_func(root, name):
    head = 'void %s(ppu_context* ctx) {' % name
    d = os.path.join(root, 'recompiled')
    for fn in sorted(os.listdir(d)):
        if not fn.endswith('.cpp'):
            continue
        p = os.path.join(d, fn)
        with open(p, encoding='utf-8', errors='surrogateescape') as f:
            text = f.read()
        i = text.find('\n' + head + '\n')
        if i >= 0:
            return p, text, i + 1
    return None, None, -1


def func_span(text, start):
    end = text.find('\n}\n', start)
    return start, (end + 3 if end >= 0 else -1)


def edit_scan(body):
    """func_0032E030: returns the new body or None."""
    lines = body.split('\n')
    done_at = [i for i, l in enumerate(lines) if l == 'loc_0032E7F0:']
    exits = [i for i, l in enumerate(lines) if i >= 2 and l.lstrip().startswith('if (')
             and 'goto loc_0032E80C;' in l and i + 1 < len(lines)
             and lines[i + 1].strip() == 'ctx->gpr[29] = ctx->gpr[28] | ctx->gpr[28];'
             and 'goto loc_0032E6E8;' in lines[i - 2]]
    if len(done_at) != 1 or len(exits) != 1:
        return None
    a, b = done_at[0], exits[0]
    # insert the later one first so the earlier index stays valid
    for idx, stmt in sorted([(a + 1, 'inf2_spin_done(0);'), (b + 1, 'inf2_spin_pass(0);')], reverse=True):
        lines.insert(idx, '        %s /* gen_spinwait.py */' % stmt)
    return '\n'.join(lines)


def edit_task(body):
    """func_0029A8EC: returns the new body or None."""
    lines = body.split('\n')
    ready = [i for i, l in enumerate(lines) if l == 'loc_0029A9B4:']
    ends = [i for i, l in enumerate(lines) if l == 'loc_0029AB38:']
    if len(ready) != 1 or len(ends) != 1:
        return None
    # the branch back to loc_0029A948 after loc_0029AB38 (within the next few statements)
    k = None
    for j in range(ends[0] + 1, min(ends[0] + 8, len(lines))):
        l = lines[j]
        if l.lstrip().startswith('if (') and 'goto loc_0029A948;' in l:
            k = j
            break
        if l.startswith('loc_'):
            break
    if k is None:
        return None
    l = lines[k]
    i = l.index('goto loc_0029A948;')
    lines[k] = l[:i] + '{ inf2_spin_pass(1); goto loc_0029A948; } /* gen_spinwait.py */' + l[i + len('goto loc_0029A948;'):]
    lines.insert(ready[0] + 1, '        inf2_spin_done(1); /* gen_spinwait.py */')
    return '\n'.join(lines)


EDITS = [('func_0032E030', edit_scan), ('func_0029A8EC', edit_task)]


def apply(root):
    od = os.path.join(root, ORIG)
    if os.path.isdir(od):
        print('gen_spinwait: already applied (%s exists)' % od, file=sys.stderr)
        return 1
    plan = {}   # path -> (orig text, new text)
    for name, fn in EDITS:
        p, text, start = find_func(root, name)
        if p is None:
            print('gen_spinwait: WARNING %s not found: left alone' % name, file=sys.stderr)
            continue
        if p in plan:
            text = plan[p][1]
            start = text.find('\nvoid %s(ppu_context* ctx) {\n' % name) + 1
        s, e = func_span(text, start)
        if e < 0:
            print('gen_spinwait: WARNING %s has no end: left alone' % name, file=sys.stderr)
            continue
        nb = fn(text[s:e])
        if nb is None:
            print('gen_spinwait: WARNING %s does not have the expected shape: left alone' % name, file=sys.stderr)
            continue
        new = text[:s] + DECL + nb + text[e:]
        plan[p] = (plan[p][0] if p in plan else text, new)
        print('gen_spinwait: %s in %s' % (name, os.path.basename(p)))
    if not plan:
        print('gen_spinwait: nothing applied')
        return 0
    os.makedirs(od)
    with open(os.path.join(od, 'MANIFEST'), 'w') as m:
        for p, (old, new) in plan.items():
            rel = os.path.relpath(p, root)
            dst = os.path.join(od, rel.replace('/', '__'))
            shutil.copy2(p, dst)
            m.write('%s %s %s\n' % (rel, md5(p), os.path.basename(dst)))
            with open(p, 'w', encoding='utf-8', errors='surrogateescape') as f:
                f.write(new)
    print('gen_spinwait: applied to %d file(s)' % len(plan))
    return 0


def revert(root):
    od = os.path.join(root, ORIG)
    if not os.path.isdir(od):
        print('gen_spinwait: nothing to revert')
        return 0
    rc = 0
    with open(os.path.join(od, 'MANIFEST')) as m:
        entries = [l.split() for l in m if l.strip()]
    for rel, want, base in entries:
        src = os.path.join(od, base)
        if md5(src) != want:
            print('gen_spinwait: REVERT FAILED, the kept copy of %s is damaged' % rel, file=sys.stderr)
            rc = 1
            continue
        shutil.copy2(src, os.path.join(root, rel))
    if rc == 0:
        shutil.rmtree(od)
        print('gen_spinwait: reverted %d file(s)' % len(entries))
    return rc


def status(root):
    print('applied' if os.path.isdir(os.path.join(root, ORIG)) else 'plain')
    return 0


def check(root):
    h = hashlib.md5()
    for name, _ in EDITS:
        p, text, start = find_func(root, name)
        if p is None:
            h.update(b'-')
            continue
        s, e = func_span(text, start)
        h.update(text[s:e].encode('utf-8', 'surrogateescape'))
    print(h.hexdigest())
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 3 or sys.argv[1] not in ('apply', 'revert', 'check', 'status'):
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    sys.exit({'apply': apply, 'revert': revert, 'check': check, 'status': status}[sys.argv[1]](os.path.abspath(sys.argv[2])))
