#!/usr/bin/env python3
"""Blank the return-address store before a direct call to a translated function that never reads it.

    python builder/elide-call-lr-stores.py <build_shards> [--check] [--ws WORKSPACE]

Why: every `bl` became `ctx->lr = <return address>;` before the call (two instructions to build the
constant and a store). Translated functions return with a C `return`, so the value only reaches the
guest stack through the callee's `mflr`/`stw` and comes back through its `lwz`/`mtlr`; nothing acts on
it. The same elision ships in other PowerPC recompilers on the Switch (SwitchWakerHD's PPC_SET_LR,
XenonRecomp's skip_lr). The translator already drops the store when the callee does not read LR at
all (leaf functions); this pass covers callees that only save and restore it.

A store `ctx->lr = 0x...u;` is blanked (the line stays, so line numbers hold) only when all hold:
- the call is a bare `MKW_STATIC_TRANSLATED_CALL(0xT, func_T, ctx);` line, reached from the store
  through context write-backs only (a boundary guard or an LR check on the call line keeps it);
- func_T's body is in base_common and uses ctx->lr only to save it (`rN = ctx->lr;` with rN only
  stored to memory or back) and to restore it (`ctx->lr = ...;`), and every function it tail-calls
  satisfies the same (an indirect tail jump, or a tail call through InvokeDirectCpu, keeps it);
- func_T is not wrapped at link time (`__wrap_func_T` in the runtime or switch/src, or named in
  switch/cmake), since natives may read LR (the THP decoder checks its caller's return address);
- nothing after the call reads ctx->lr before the next label.

Only base_common shards are edited: Retro Rewind code calls through InvokeDirectCpu and keeps its
stores. Guest stack traces show stale return addresses for elided frames. Idempotent.
KARTPAD_LR_ELISION=0 skips the elision.

It also, always:
- publishes again the registers the translator left unpublished (`// kp-nv: ctx->gpr[N] = rN;`, `// kp-nx:`,
  and the volatile fpr/cr/ctr forms) before a call to a function wrapped at link time: such a native may read its
  caller's registers (the THP decoder checks r23-r30), which the translator cannot see;
- restores the nonvolatile write-backs (`// kp-dead: ctx->gpr[N] = rN;`, N >= 13) at the returns of a
  function holding a boundary guard (`kartpad::...Boundary`, `PublishArchiveWaitCheckpoint`) or one of the
  calls above: the translator leaves a preserved register unpublished at a return only when the body never
  published it, and these publish resident registers behind its back.
"""
from __future__ import annotations

import os
import pathlib
import re
import sys

HEADER = re.compile(r'^extern "C" (?:inline )?(?:MKW_PPC_ALWAYS_INLINE_BODY )?void (func_[0-9A-F]{8})\(CpuContext\* MKW_RESTRICT ctx\)$', re.M)
LR_STORE = re.compile(r'^(\s*)ctx->lr = 0x[0-9A-Fa-f]{8}u;$')
FLUSH = re.compile(r'^\s*(?:ctx->(?:gpr|fpr)\[\d+\](?:\.\w+)? = \w+(?:\.\w+)?;|ctx->(?:cr|ctr|xer) = \w+;|// kp-(?:dead|nv|nx): .*)?$')
STATIC_CALL = re.compile(r'^\s*MKW_STATIC_TRANSLATED_CALL\(0x([0-9A-Fa-f]{8})u, (func_[0-9A-F]{8}), ctx\);$')
ANY_CALL = re.compile(r'^\s*(?:MKW_STATIC_TRANSLATED_CALL\(0x([0-9A-Fa-f]{8})u|InvokeDirectCpu\w*<0x([0-9A-Fa-f]{8})u>|(InvokeIndirectJump)\()')
RELOAD = re.compile(r'^\s*(?:\w+ = ctx->(?:gpr|fpr)\[\d+\];|(?:cr|ctr|xer|mkw_gqr\d) = ctx->\w+(?:\[\d+\])?;)?$')
LABEL = re.compile(r'^(?:\[\[maybe_unused\]\] )?\w+:$')
MFLR = re.compile(r'^\s*(r\d+) = ctx->lr;$')
LR_WRITE = re.compile(r'^\s*ctx->lr = [^;]+;$')


def save_only_use(line: str, reg: str) -> bool:
    """True when `line` only stores `reg` (the value read from LR) somewhere."""
    s = line.strip()
    if s in (f'ctx->lr = {reg};',) or re.fullmatch(r'ctx->gpr\[\d+\] = ' + reg + ';', s):
        return True
    return bool(re.fullmatch(r'MemoryInline::\w*Write\w*\(.*, ' + reg + r'\);', s))


def body_needs_lr(body: list[str]) -> tuple[bool, set[str]]:
    """(reads LR beyond save/restore, functions it tail-calls statically). Tail calls through
    InvokeDirectCpu or InvokeIndirectJump count as reading it."""
    tails: set[str] = set()
    for i, line in enumerate(body):
        if 'ctx->lr' in line and not LR_WRITE.match(line):
            m = MFLR.match(line)
            if not m:
                return True, tails
            reg = m.group(1)
            for nxt in body[i + 1:]:
                if re.match(r'^\s*' + reg + r' = ', nxt):
                    break
                if re.search(r'\b' + reg + r'\b', nxt) and not save_only_use(nxt, reg):
                    return True, tails
        call = ANY_CALL.match(line)
        if call:
            # A call with no return-address store before it, followed by `return;`: a tail call.
            j = i - 1
            while j >= 0 and FLUSH.match(body[j]) and not LR_STORE.match(body[j]):
                j -= 1
            if j >= 0 and LR_STORE.match(body[j]):
                continue
            k = i + 1
            while k < len(body) and RELOAD.match(body[k]):
                k += 1
            if k < len(body) and body[k].strip() == 'return;':
                if call.group(1):
                    tails.add('func_' + call.group(1).upper())
                else:
                    return True, tails
    return False, tails


def split_functions(text: str) -> list[tuple[str, int, int]]:
    heads = [(m.group(1), m.start()) for m in HEADER.finditer(text)]
    return [(name, start, heads[n + 1][1] if n + 1 < len(heads) else len(text)) for n, (name, start) in enumerate(heads)]


def wrapped_targets(ws: pathlib.Path) -> set[str]:
    names: set[str] = set()
    for p in (ws / 'switch/cmake').glob('*.cmake'):
        names |= {n.upper().replace('FUNC_', 'func_') for n in re.findall(r'func_[0-9A-Fa-f]{8}', p.read_text(encoding='utf-8', errors='replace'))}
    for root in (ws / 'switch/src', ws / 'build/wiicompiled-fpscr/runtime/src', ws / 'build/wiicompiled-fpscr/runtime/include'):
        for p in root.rglob('*'):
            if p.suffix in ('.cpp', '.h', '.inc', '.c'):
                for n in re.findall(r'__wrap_(func_[0-9A-Fa-f]{8})', p.read_text(encoding='utf-8', errors='replace')):
                    names.add('func_' + n[5:].upper())
    return names


def find_ws(shards: pathlib.Path) -> pathlib.Path | None:
    for parent in shards.resolve().parents:
        if (parent / 'switch/cmake').is_dir() and (parent / 'build/wiicompiled-fpscr/runtime/src').is_dir():
            return parent
    return None


def elide(text: str, needs: dict[str, bool], keep: set[str]) -> tuple[str, int]:
    lines = text.split('\n')
    count = 0
    for i, line in enumerate(lines):
        m = LR_STORE.match(line)
        if not m:
            continue
        j = i + 1
        while j < len(lines) and FLUSH.match(lines[j]) and not LR_STORE.match(lines[j]):
            j += 1
        call = STATIC_CALL.match(lines[j]) if j < len(lines) else None
        if not call:
            continue
        target = call.group(2)
        if target in keep or needs.get(target, True):
            continue
        k = j + 1
        read_after = False
        while k < len(lines) and not LABEL.match(lines[k]) and lines[k] != '}' and not ANY_CALL.match(lines[k]):
            if 'ctx->lr' in lines[k] and not LR_WRITE.match(lines[k]):
                read_after = True
                break
            k += 1
        if read_after:
            continue
        lines[i] = ''
        count += 1
    return '\n'.join(lines), count


GUARD = re.compile(r'kartpad::(?:\w+Boundary\b|PublishArchiveWaitCheckpoint\b)')
DEAD_NONVOLATILE = re.compile(r'^(\s*)// kp-dead: (ctx->gpr\[(?:1[3-9]|2\d|3[01])\] = r\d+;)$', re.M)


UNPUBLISHED = re.compile(r'^(\s*)// kp-n[vx]: (ctx->(?:gpr\[\d+\] = r\d+|fpr\[\d+\] = f\d+|cr = cr|ctr = ctr);)$')
TARGET_CALL = re.compile(r'^\s*(?:MKW_STATIC_TRANSLATED_CALL\(0x([0-9A-Fa-f]{8})u|InvokeDirectCpu\w*<0x([0-9A-Fa-f]{8})u>)')


def republish(body: str, wrapped: set[str]) -> tuple[str, int]:
    """Uncomments the unpublished nonvolatile write-backs before every call to a wrapped target."""
    lines = body.split('\n')
    count = 0
    for i, line in enumerate(lines):
        m = TARGET_CALL.match(line)
        if not m or 'func_' + (m.group(1) or m.group(2)).upper() not in wrapped:
            continue
        j = i - 1
        while j >= 0 and (FLUSH.match(lines[j]) or LR_STORE.match(lines[j])):
            u = UNPUBLISHED.match(lines[j])
            if u:
                lines[j] = u.group(1) + u.group(2)
                count += 1
            j -= 1
    return '\n'.join(lines), count


def restore_guarded(text: str, wrapped: set[str] | None = None) -> tuple[str, int]:
    """Republishes before wrapped calls, then puts back the nonvolatile write-backs of every function that
    holds a boundary guard or such a call. Returns (text, write-backs restored)."""
    count = 0
    parts = []
    last = 0
    for name, start, end in split_functions(text):
        body = text[start:end]
        body, republished = republish(body, wrapped or set())
        if republished or GUARD.search(body):
            body, n = DEAD_NONVOLATILE.subn(r'\1\2', body)
            count += n + republished
        parts.append(text[last:start])
        parts.append(body)
        last = end
    parts.append(text[last:])
    return ''.join(parts), count


def self_test() -> None:
    saver = ['    r0 = ctx->lr;', '    MemoryInline::FlatWriteRam32At(r1, 20, r0);', '    r0 = MemoryInline::FlatRead32At(r1, 20);',
             '    ctx->lr = r0;', '    return;']
    assert body_needs_lr(saver) == (False, set())
    assert body_needs_lr(['    r3 = ctx->lr;', '    r4 = (r3 + 4);', '    return;'])[0]
    assert body_needs_lr(['    InvokeIndirectJump(ctx->lr, ctx);', '    return;'])[0]
    assert body_needs_lr(['    MKW_STATIC_TRANSLATED_CALL(0x80001000u, func_80001000, ctx);', '    r3 = ctx->gpr[3];', '    return;']) == (False, {'func_80001000'})
    assert body_needs_lr(['    InvokeIndirectJump(ctr, ctx);', '    return;'])[0]
    site = ['    ctx->lr = 0x80002004u;', '    ctx->gpr[3] = r3;', '', '    MKW_STATIC_TRANSLATED_CALL(0x80001000u, func_80001000, ctx);',
            '    r3 = ctx->gpr[3];']
    out, n = elide('\n'.join(site), {'func_80001000': False}, set())
    assert n == 1 and out.split('\n')[0] == '' and len(out.split('\n')) == len(site)
    assert elide('\n'.join(site), {'func_80001000': True}, set())[1] == 0
    assert elide('\n'.join(site), {'func_80001000': False}, {'func_80001000'})[1] == 0
    checked = site + ['    if (ctx->lr != 0x80002004u) { goto loc_80002010; }']
    assert elide('\n'.join(checked), {'func_80001000': False}, set())[1] == 0
    guarded = ('extern "C" void func_80003000(CpuContext* MKW_RESTRICT ctx)\n{\n'
               '    { kartpad::SceneRegisterBoundary b(ctx->gpr, r1, {r26}, 0x1u, ctx->lr); f(ctx); }\n'
               '    // kp-dead: ctx->gpr[26] = r26;\n    // kp-dead: ctx->gpr[5] = r5;\n    return;\n}\n'
               'extern "C" void func_80004000(CpuContext* MKW_RESTRICT ctx)\n{\n    // kp-dead: ctx->gpr[26] = r26;\n}\n')
    out, n = restore_guarded(guarded)
    assert n == 1 and '    ctx->gpr[26] = r26;\n    // kp-dead: ctx->gpr[5]' in out and out.count('// kp-dead: ctx->gpr[26]') == 1
    wrapped_call = ('extern "C" void func_80005000(CpuContext* MKW_RESTRICT ctx)\n{\n    // kp-nv: ctx->gpr[30] = r30;\n'
                    '    ctx->gpr[3] = r3;\n    MKW_STATIC_TRANSLATED_CALL(0x805FBB60u, func_805FBB60, ctx);\n'
                    '    // kp-dead: ctx->gpr[30] = r30;\n    return;\n}\n')
    out, n = restore_guarded(wrapped_call, {'func_805FBB60'})
    assert n == 2 and '// kp-' not in out
    assert restore_guarded(wrapped_call, {'func_80006000'})[1] == 0
    volatile_call = ('extern "C" void func_80007000(CpuContext* MKW_RESTRICT ctx)\n{\n    // kp-nv: ctx->gpr[12] = r12;\n'
                     '    // kp-nx: ctx->fpr[0] = f0;\n    // kp-nv: ctx->cr = cr;\n    // kp-nx: ctx->ctr = ctr;\n'
                     '    MKW_STATIC_TRANSLATED_CALL(0x805FBB60u, func_805FBB60, ctx);\n    return;\n}\n')
    out, n = restore_guarded(volatile_call, {'func_805FBB60'})
    assert n == 4 and '// kp-' not in out and '    ctx->cr = cr;\n    ctx->ctr = ctr;\n' in out


def main() -> int:
    self_test()
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    shards = pathlib.Path(sys.argv[1])
    ws = pathlib.Path(sys.argv[sys.argv.index('--ws') + 1]) if '--ws' in sys.argv else find_ws(shards)
    if ws is None:
        print('elide-call-lr-stores: no switch/cmake and staged runtime above the shards; nothing changed')
        return 0
    keep = wrapped_targets(ws)
    restored = 0
    for p in sorted((shards / 'base_common').glob('shard_*.cpp')):
        text = p.read_text(encoding='utf-8')
        out, n = restore_guarded(text, keep)
        if n:
            restored += n
            if '--check' not in sys.argv:
                p.write_text(out, encoding='utf-8')
    print(f'elide-call-lr-stores: {restored} nonvolatile write-backs restored around boundary guards and wrapped calls')
    if os.environ.get('KARTPAD_LR_ELISION') == '0':
        print('elide-call-lr-stores: elision skipped (KARTPAD_LR_ELISION=0)')
        return 0
    files = sorted((shards / 'base_common').glob('shard_*.cpp'))
    texts = {p: p.read_text(encoding='utf-8') for p in files}
    direct: dict[str, bool] = {}
    tails: dict[str, set[str]] = {}
    for text in texts.values():
        for name, start, end in split_functions(text):
            needs, t = body_needs_lr(text[start:end].split('\n'))
            direct[name] = direct.get(name, False) or needs
            tails.setdefault(name, set()).update(t)
    needs = dict(direct)
    changed = True
    while changed:
        changed = False
        for name, ts in tails.items():
            if not needs[name] and any(needs.get(t, True) for t in ts):
                needs[name] = True
                changed = True
    total = 0
    for p, text in texts.items():
        out, n = elide(text, needs, keep)
        if n:
            total += n
            if '--check' not in sys.argv:
                p.write_text(out, encoding='utf-8')
    print(f'elide-call-lr-stores: {total} return-address stores blanked in {len(files)} shards; '
          f'{sum(needs.values())} of {len(needs)} functions read LR (kept), {len(keep)} wrapped targets kept')
    return 0


if __name__ == '__main__':
    sys.exit(main())
