#!/usr/bin/env python3
"""Blank the return-address store before a call whose callee never uses it.

    python builder/elide-call-lr-stores.py <build_shards> [--check] [--ws WORKSPACE]

Why: every `bl` became `ctx->lr = <return address>;` before the call (two instructions to build the
constant and a store). Translated functions return with a C `return` and, since the translator leaves out the
saving and restoring of LR (GuestReturnAddress), hardly any reads it. The same elision ships in other PowerPC
recompilers on the Switch (SwitchWakerHD's PPC_SET_LR, XenonRecomp's skip_lr).

A store `ctx->lr = 0x...u;` is blanked (the line stays, so line numbers hold) only when all hold:
- the next line but for context write-backs is a bare call: MKW_STATIC_TRANSLATED_CALL, InvokeDirectCpu or
  InvokeIndirectCpu (a boundary guard or an LR check on the call line keeps it);
- the callee does not use the LR it is entered with (link_use), nor hand it on, by a call without a return
  address of its own, to a function that does. Merely saving and restoring it is no use. A direct call can reach
  every translation of its address, an indirect call every address-taken function (return_write_back.json and
  mod_address_taken.json; without those lists, any);
- the callee is not wrapped at link time (`__wrap_func_T` in the runtime or switch/src, or named in switch/cmake)
  nor a native, since those may read LR (the THP decoder checks its caller's return address);
- nothing after the call reads ctx->lr before the next label;
- the caller is not part of the REL loader: the runtime lets it write into code only while LR points into it
  (recomp_mod_loader.cpp, IsKnownBaseRelLoaderWrite).

A function that uses its LR but gets a stale one from a caller without a return address stops the build: the
translator must keep that caller's (GuestReturnAddress).

Guest stack traces show stale return addresses, and perf.cfg's indirect_profile, which keys call sites by LR, needs a
build with KARTPAD_LR_ELISION=0, which skips the elision. Idempotent.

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

import json
import os
import pathlib
import re
import sys

PARTS = ('base_common', 'retro_portable_sensitive', 'retro_mod')  # what a game build compiles
HEADER = re.compile(r'^extern "C" (?:inline )?(?:MKW_PPC_ALWAYS_INLINE_BODY )?void (\w+)\(CpuContext\* MKW_RESTRICT ctx\)$', re.M)
LR_STORE = re.compile(r'^(\s*)ctx->lr = 0x[0-9A-Fa-f]{8}u;$')
FLUSH = re.compile(r'^\s*(?:ctx->(?:gpr|fpr)\[\d+\](?:\.\w+)? = \w+(?:\.\w+)?;|ctx->(?:cr|ctr|xer) = \w+;|// kp-(?:dead|nv|nx): .*)?$')
CALL = re.compile(r'\b(?:MKW_STATIC_TRANSLATED_CALL\(0x([0-9A-Fa-f]{8})u, (\w+), ctx\)|InvokeDirectCpu\w*<0x([0-9A-Fa-f]{8})u>\(ctx\)|InvokeIndirect(?:Cpu|Jump)\()')
BARE_CALL = re.compile(r'^\s*(?:MKW_STATIC_TRANSLATED_CALL\([^()]*\)|InvokeDirectCpu<[^()]*>\(ctx\)|InvokeIndirectCpu\([^()]*\));$')
GOTO = re.compile(r'\bgoto (\w+);')
RELOAD = re.compile(r'^\s*(?:\w+ = ctx->(?:gpr|fpr)\[\d+\];|(?:cr|ctr|xer|mkw_gqr\d) = ctx->\w+(?:\[\d+\])?;)?$')
LABEL = re.compile(r'^(?:\[\[maybe_unused\]\] )?\w+:$')
MFLR = re.compile(r'^\s*(r\d+) = ctx->lr;$')
LR_WRITE = re.compile(r'^\s*ctx->lr = [^;]+;$')
# A return address of the body's own, or the 0 the translator puts before a branch into a hook (never blanked).
LR_OWN = re.compile(r'^\s*ctx->lr = (?:0x[0-9A-Fa-f]{8}u|0);$')


def used(lines: list[str], start: int, reg: str) -> str | None:
    """What the code from `start` on does with `reg`, just read from LR, beyond storing it and putting it back:
    None, 'skip' (it returns past the call, LR + n), or 'use'. Textual, up to the next write of `reg`."""
    for i in range(start, len(lines)):
        s = lines[i].strip()
        if not re.search(rf'\b{reg}\b', s) or s.startswith('//') or s == f'ctx->lr = {reg};' or \
                s.startswith('if (!MemoryInline::WriteResolvedPair32(') or \
                re.fullmatch(rf'MemoryInline::\w*Write\w*\(.*, {reg}\);', s):
            continue
        if s == f'ctx->srr0 = {reg};':
            return None  # rfi, which returns like blr
        if re.fullmatch(rf'ctx->gpr\[\d+\] = {reg};', s) and not 3 <= int(reg[1:]) <= 10:
            continue
        if re.fullmatch(rf'{reg} = \({reg} \+ \d+\);', s) and f'ctx->lr = {reg};' in \
                [l.strip() for l in lines[i + 1:i + 16] if l.strip() not in ('', '{', '}') and not LABEL.match(l)][:3]:
            return 'skip'
        if s.startswith(f'{reg} = ') and not re.search(rf'\b{reg}\b', s[len(reg):]):
            return None
        return 'use'
    return None


def own_link(lines: list[str]) -> list[bool]:
    """Per line, whether LR holds a return address this body has set, on every path there (not the one it was entered with)."""
    blocks = [['', 0, len(lines)]]
    for i, line in enumerate(lines):
        if LABEL.match(line):
            blocks[-1][2] = i
            blocks.append([line.split()[-1][:-1], i + 1, len(lines)])
    index = {label: k for k, (label, _, _) in enumerate(blocks)}
    entry = [False] + [True] * (len(blocks) - 1)
    at = [False] * len(lines)
    todo = list(range(len(blocks)))
    while todo:
        k = todo.pop()
        state, falls, out = entry[k], True, []
        for i in range(blocks[k][1], blocks[k][2]):
            at[i] = state
            s = lines[i].strip()
            if s in ('', '{', '}') or s.startswith('//'):
                continue
            out += [(index[g], state) for g in GOTO.findall(s) if g in index]
            falls = not s.startswith('goto ') and s != 'return;'
            if LR_WRITE.match(lines[i]):
                state = bool(LR_OWN.match(lines[i]))
        if falls and k + 1 < len(blocks):
            out.append((k + 1, state))
        for successor, value in out:
            if entry[successor] and not value:
                entry[successor] = False
                todo.append(successor)
    return at


def callee_of(call: re.Match) -> str:
    """The symbol a call names, the address for InvokeDirectCpu, '*' for an indirect call."""
    return call.group(2) or (call.group(3) or '*').upper()


def without_own_address(lines: list[str]) -> list[tuple[int, str]]:
    """The calls (line, callee) that no return-address store precedes: tail calls, hooks, and callees the translator
    knows not to read LR."""
    out = []
    for i, line in enumerate(lines):
        call = CALL.search(line) if 'Invoke' in line or 'MKW_STATIC' in line else None
        if call:
            j = i - 1
            while j >= 0 and FLUSH.match(lines[j]) and not LR_OWN.match(lines[j]):
                j -= 1
            if j < 0 or not LR_OWN.match(lines[j]):
                out.append((i, callee_of(call)))
    return out


def link_use(lines: list[str]) -> str | None:
    """How a body uses the LR it is entered with (see `used`; None: at most saves and restores it)."""
    reads = [i for i, line in enumerate(lines) if 'ctx->lr' in line and not LR_WRITE.match(line)]
    if not reads:
        return None
    own = own_link(lines)
    kinds = set()
    for i in reads:
        # After `mtlr rN`, `blrl` jumps to rN: no use of the caller's address.
        if own[i] or LR_WRITE.match(lines[i - 1]):
            continue
        m = MFLR.match(lines[i])
        kinds.add(used(lines, i + 1, m.group(1)) if m else 'use')
    return 'use' if 'use' in kinds else 'skip' if 'skip' in kinds else None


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


def in_rel_loader(name: str) -> bool:
    address = int(re.search(r'[0-9A-F]{8}', name).group(), 16)
    return 0x8000A000 <= address < 0x8000A400 or 0x801A6000 <= address < 0x801A7000


class Program:
    """Who uses the return address it is called with, over all shards."""

    def __init__(self, bodies, keep: set[str], address_taken: set[int] | None, mod_taken: set[int] | None = None):
        self.keep = keep
        self.variants: dict[str, set[str]] = {}
        self.uses: dict[str, str] = {}
        passes_on: dict[str, set[str]] = {}
        for name, lines in bodies:
            if m := re.search(r'([0-9A-F]{8})(?:_retro_rewind)?$', name):
                self.variants.setdefault(m.group(1), set()).add(name)
            use = link_use(lines)
            if use and self.uses.get(name) != 'use':
                self.uses[name] = use
            for _, callee in without_own_address(lines):
                passes_on.setdefault(callee, set()).add(name)
        # Whoever hands its LR on uses it like the callee does.
        known = {name for names in self.variants.values() for name in names}
        todo = list(self.uses)
        while todo:
            name = todo.pop()
            for caller in passes_on.get(name, set()) | passes_on.get(name.removesuffix('_retro_rewind')[-8:], set()):
                if caller in known and self.uses.get(caller) not in ('use', self.uses[name]):
                    self.uses[caller] = self.uses[name]
                    todo.append(caller)
        # A stale LR does no harm to a skipping hook called indirectly: nothing looks at LR after such a call.
        def reachable(name: str) -> bool:
            address = int(name.removesuffix('_retro_rewind')[-8:], 16)
            return address_taken is None or address in address_taken or \
                (address in mod_taken if mod_taken is not None else name.startswith('rr_'))
        self.indirect = sorted(name for name, use in self.uses.items() if use == 'use' and reachable(name))

    def ignores(self, callee: str) -> bool:
        """True when no function the call can reach uses the return address."""
        if callee == '*':
            return not self.indirect
        reached = {callee} if callee in self.variants.get(callee.removesuffix('_retro_rewind')[-8:], ()) else self.variants.get(callee)
        return bool(reached) and not any(name in self.uses or name in self.keep for name in reached) and \
            'func_' + callee.removesuffix('_retro_rewind')[-8:] not in self.keep

    def stale(self, name: str, lines: list[str]) -> str | None:
        """A callee that uses LR but gets an old one of this body's; None when there is none."""
        wrong = [(i, callee) for i, callee in without_own_address(lines)
                 if callee != '*' and any(self.uses.get(v) == 'use' for v in self.variants.get(callee, {callee}))]
        if not wrong:
            return None
        own = own_link(lines)
        return next((callee for i, callee in wrong if own[i]), None)


def elide(text: str, program: Program) -> tuple[str, int]:
    lines = text.split('\n')
    count = 0
    loader = False
    for i, line in enumerate(lines):
        header = HEADER.match(line)
        if header:
            loader = in_rel_loader(header.group(1))
        if loader or not LR_STORE.match(line):
            continue
        j = i + 1
        while j < len(lines) and FLUSH.match(lines[j]) and not LR_STORE.match(lines[j]):
            j += 1
        if j == len(lines) or not BARE_CALL.match(lines[j]) or not program.ignores(callee_of(CALL.search(lines[j]))):
            continue
        k = j + 1
        read_after = False
        while k < len(lines) and not LABEL.match(lines[k]) and lines[k] != '}' and not CALL.search(lines[k]):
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
PRIVATE = '// kp-private'  # the translator's mark on a register that never reaches CpuContext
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
        guarded = GUARD.search(body)
        if guarded and PRIVATE in body:
            raise SystemExit(f'elide-call-lr-stores: {name} holds a boundary guard but keeps registers private; '
                             'add it to GuestPrivateRegisters.Guarded in the translator')
        if republished or guarded:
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
    assert link_use(saver) is None
    assert link_use(['    r3 = ctx->lr;', '    r4 = (r3 + 4);', '    return;']) == 'use'
    assert link_use(['    r3 = ctx->lr;', '    ctx->gpr[3] = r3;', '    return;']) == 'use'
    assert link_use(['    r3 = ctx->lr;', '    ctx->srr0 = r3;', '    ctx->gpr[3] = r3;', '    return;']) is None
    assert link_use(['    r12 = ctx->lr;', '    r12 = (r12 + 8);', '    ctx->lr = r12;', '    return;']) == 'skip'
    assert link_use(['    switch (ctx->lr) {', '    }', '    return;']) == 'use'
    assert link_use(['    ctx->lr = r3;', '    addr = ctx->lr;', '    ctx->lr = 0x80002004u;', '    InvokeIndirectCpu(addr, ctx);', '    return;']) is None
    pic = ['    r0 = ctx->lr;', '    ctx->lr = 0x81800008u;', '    goto loc_link;', '    loc_81800008:'.strip(), '    r30 = ctx->lr;',
           '    r0 = MemoryInline::FlatRead32At(r30, -16);', '    return;', 'loc_link:', '    ctx->lr = 0x81800008u;', '    goto loc_81800008;']
    assert link_use(pic) is None and link_use(pic[:-2] + pic[-1:]) is None and link_use(pic[2:-2] + pic[-1:]) == 'use'

    def call(target: str, store: bool = True, after: str = '    r3 = ctx->gpr[3];') -> list[str]:
        return (['    ctx->lr = 0x80002004u;'] if store else []) + ['    ctx->gpr[3] = r3;', '', f'    {target}', after]

    def elided(site: list[str], callee: list[str], name: str = 'func_80002000', keep: set[str] = frozenset(), taken=frozenset()) -> int:
        bodies = [('func_80001000', callee), (name, site)]
        text = f'extern "C" void {name}(CpuContext* MKW_RESTRICT ctx)\n' + '\n'.join(site)
        out, n = elide(text, Program(bodies, keep, taken))
        assert len(out.split('\n')) == len(text.split('\n')) and out.count('ctx->lr = 0x') == text.count('ctx->lr = 0x') - n
        return n

    user = ['    r4 = ctx->lr;', '    r4 = (r4 & 1);', '    return;']
    static, dynamic, indirect = ('MKW_STATIC_TRANSLATED_CALL(0x80001000u, func_80001000, ctx);', 'InvokeDirectCpu<0x80001000u>(ctx);',
                                 'InvokeIndirectCpu(ctr, ctx);')
    for form in (static, dynamic):
        assert elided(call(form), saver) == 1 and elided(call(form), user) == 0
        assert elided(call(form), saver, keep={'func_80001000'}) == 0
        assert elided(call(form), saver, name='func_801A6100') == 0
        assert elided(call(form, after='    if (ctx->lr != 0x80002004u) { goto loc_80002010; }'), saver) == 0
        assert elided(call('{ kartpad::SceneRegisterBoundary b(ctx->gpr, ctx->lr); ' + form + ' }'), saver) == 0
    assert elided(call('InvokeDirectCpu<0x80009000u>(ctx);'), saver) == 0  # a native
    assert elided(call(indirect), saver) == 1 and elided(call(indirect), user) == 1
    assert elided(call(indirect), user, taken={0x80001000}) == 0 and elided(call(indirect), user, taken=None) == 0
    assert Program([('rr_kamek_80001000', user)], set(), {1}).indirect and not Program([('rr_kamek_80001000', user)], set(), {1}, {2}).indirect
    assert link_use(['    r31 = ctx->lr;', '    if (((cr & 0x20000000u) == 0)) {', '        goto loc_80001010;', '    }', '}', '[[maybe_unused]] loc_8000100C:',
                     '{', '    r31 = (r31 + 20);', '}', '[[maybe_unused]] loc_80001010:', '{', '    ctx->lr = r31;', '    return;', '}']) == 'skip'
    tail = call(static, store=False, after='    return;')
    assert Program([('func_80001000', user), ('func_80002000', tail)], set(), set()).uses['func_80002000'] == 'use'
    assert Program([('func_80001000', user), ('func_80002000', tail)], set(), set()).stale('func_80002000', tail) is None
    clobbered = ['    ctx->lr = 0x80002004u;', '    InvokeIndirectCpu(ctr, ctx);'] + tail
    assert Program([('func_80001000', user), ('func_80002000', clobbered)], set(), set()).stale('func_80002000', clobbered) == 'func_80001000'
    hook = ['    ctx->lr = 0;', '    ' + static, '    if (ctx->lr != 0x00000000u) {', '        return;', '    }', '    return;']
    assert link_use(hook) is None and elided(hook, user) == 0
    assert Program([('func_80001000', user), ('func_80002000', hook)], set(), set()).stale('func_80002000', hook) is None
    guarded = ('extern "C" void func_80003000(CpuContext* MKW_RESTRICT ctx)\n{\n'
               '    { kartpad::SceneRegisterBoundary b(ctx->gpr, r1, {r26}, 0x1u, ctx->lr); f(ctx); }\n'
               '    // kp-dead: ctx->gpr[26] = r26;\n    // kp-dead: ctx->gpr[5] = r5;\n    return;\n}\n'
               'extern "C" void func_80004000(CpuContext* MKW_RESTRICT ctx)\n{\n    // kp-dead: ctx->gpr[26] = r26;\n}\n')
    try:
        restore_guarded(guarded.replace('{\n', '{\n    uint32_t r26 = 0; // kp-private\n', 1))
        raise AssertionError('a private register in a guarded function went unnoticed')
    except SystemExit:
        pass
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
    texts = {p: p.read_text(encoding='utf-8') for part in PARTS for p in sorted((shards / part).glob('shard_*.cpp'))}
    bodies = [(name, text[start:end].split('\n')) for text in texts.values() for name, start, end in split_functions(text)]
    table = shards.parent / 'return_write_back.json'
    taken = set(json.loads(table.read_text(encoding='utf-8')).get('addressTaken') or ()) if table.is_file() else None
    mod = table.with_name('mod_address_taken.json')
    program = Program(bodies, keep, taken or None, set(json.loads(mod.read_text(encoding='utf-8'))) if mod.is_file() else None)
    stale = {f'{name} -> {callee}' for name, lines in bodies if (callee := program.stale(name, lines))}
    if stale:
        raise SystemExit('elide-call-lr-stores: these pass a stale LR to a function that uses it; the translator must keep '
                         'their return address (GuestReturnAddress): ' + ', '.join(sorted(stale)))
    total = 0
    for p, text in texts.items():
        out, n = elide(text, program)
        total += n
        if n and '--check' not in sys.argv:
            p.write_text(out, encoding='utf-8')
    print(f'elide-call-lr-stores: {total} return-address stores blanked in {len(texts)} shards; '
          f'{len(program.uses)} of {len({name for name, _ in bodies})} functions use theirs, {len(keep)} wrapped targets kept')
    if program.indirect:
        print('elide-call-lr-stores: stores before indirect calls kept for', ', '.join(program.indirect))
    return 0


if __name__ == '__main__':
    sys.exit(main())
