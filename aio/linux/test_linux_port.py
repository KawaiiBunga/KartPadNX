"""Offline checks of kpnx_aio.py's Linux paths (no network, disc or toolkit): python3 aio/linux/test_linux_port.py"""
import contextlib, io, json, os, stat, struct, subprocess, sys, tarfile, tempfile, zipfile
from pathlib import Path
AIO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(AIO / 'pipeline'))
import kpnx_aio as k

tmp = Path(tempfile.mkdtemp())
ok = []
def check(name, cond):
    print(('PASS ' if cond else 'FAIL ') + name); ok.append(cond)

# ---- extract_tar: strip, include, modes, symlinks, hard links, links that leave the tree
arc = tmp / 'layer.tar.gz'
with tarfile.open(arc, 'w:gz') as t:
    def add(name, data=b'x', mode=0o644, typ=None, link=None):
        ti = tarfile.TarInfo(name); ti.mode = mode
        if typ: ti.type = typ; ti.linkname = link
        else: ti.size = len(data)
        t.addfile(ti, io.BytesIO(data) if not typ else None)
    add('opt/devkitpro/devkitA64/bin/aarch64-none-elf-g++', b'#!elf', 0o755)
    add('opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc', typ=tarfile.SYMTYPE, link='aarch64-none-elf-g++')
    add('opt/devkitpro/tools/bin/elf2nro', b'bin', 0o755)
    add('opt/devkitpro/tools/bin/elf2nro-hard', typ=tarfile.LNKTYPE, link='opt/devkitpro/tools/bin/elf2nro')
    add('opt/devkitpro/libnx/switch.ld', b'ld', 0o644)
    add('opt/devkitpro/libnx/abs', typ=tarfile.SYMTYPE, link='/opt/devkitpro/libnx/switch.ld')
    add('opt/devkitpro/libnx/outside', typ=tarfile.SYMTYPE, link='/usr/lib/x')
    add('opt/devkitpro/libnx/escape', typ=tarfile.SYMTYPE, link='../../../../etc/passwd')
    add('opt/devkitpro/libnx/escape-hard', typ=tarfile.LNKTYPE, link='opt/devkitpro/../secret')
    add('opt/devkitpro/pacman/skip', b'no')
    add('usr/other', b'no')
(tmp / 'secret').write_bytes(b'outside')
dest = tmp / 'dkp'
k.extract_tar(arc, dest, 'r:gz', strip='opt/devkitpro/', include=['devkitA64/', 'libnx/', 'tools/'])
g = dest / 'devkitA64/bin/aarch64-none-elf-g++'
check('tar: exec bit kept', os.access(g, os.X_OK))
check('tar: data file not executable', not os.access(dest / 'libnx/switch.ld', os.X_OK))
sl = dest / 'devkitA64/bin/aarch64-none-elf-gcc'
check('tar: relative symlink kept', sl.is_symlink() and sl.resolve() == g.resolve())
ab = dest / 'libnx/abs'
check('tar: absolute symlink made relative', ab.is_symlink() and not os.readlink(ab).startswith('/')
      and ab.resolve() == (dest / 'libnx/switch.ld').resolve())
check('tar: links that leave the tree skipped', not any(os.path.lexists(dest / 'libnx' / n) for n in ('outside', 'escape', 'escape-hard')))
check('tar: hard link usable', (dest / 'tools/bin/elf2nro-hard').read_bytes() == b'bin')
check('tar: include filter', not (dest / 'pacman').exists() and not (dest / 'usr').exists())

# ---- extract_zip keeps the x bit
z = tmp / 't.zip'
with zipfile.ZipFile(z, 'w') as zf:
    zi = zipfile.ZipInfo('ninja'); zi.create_system = 3; zi.external_attr = (0o755 | stat.S_IFREG) << 16
    zf.writestr(zi, b'n')
    zf.writestr('plain.txt', b'p')
k.extract_zip(z, tmp / 'z')
check('zip: exec bit kept', os.access(tmp / 'z/ninja', os.X_OK) and not os.access(tmp / 'z/plain.txt', os.X_OK))

# ---- FST parse + FNV
fst, nametab, offs = bytearray(), b'', []
for n in (b'a.bin', b'dir', b'b.bin'):
    offs.append(len(nametab)); nametab += n + b'\0'
fst += struct.pack('>III', 1 << 24, 0, 4)                 # root, 4 entries
fst += struct.pack('>III', offs[0], 0, 100)               # file a.bin size 100
fst += struct.pack('>III', (1 << 24) | offs[1], 0, 4)     # dir 'dir', ends at index 4
fst += struct.pack('>III', offs[2], 0, 7)                 # file dir/b.bin size 7
check('fst: paths and sizes', k.fst_files(bytes(fst) + nametab) == [('a.bin', 100), ('dir/b.bin', 7)])
check('fnv1a known vector', k.fnv1a(b'a') == 0xaf63dc4c8601ec8c)

# ---- wrappers for host programs the layer lacks
dkp = tmp / 'tree'
def mk(rel, content=b'\x7fELF'):
    p = dkp / rel; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(content); os.chmod(p, 0o755)
mk('tools/bin/elf2nro'); mk('tools/bin/nacptool'); mk('tools/bin/bin2s')   # uam deliberately missing
mk('portlibs/switch/bin/aarch64-none-elf-pkg-config', b'#!/bin/sh\nexec pkg-config /opt/devkitpro\n')
manifest = k.load_manifest(str(AIO / 'manifest/tools.json'))
tools = k.Tools(tmp / 'data', manifest, None)
tools.dkp = dkp
with contextlib.redirect_stdout(io.StringIO()):
    tools.install_wrappers()
    tools.install_wrappers()
uam, pc = dkp / 'tools/bin/uam', dkp / 'portlibs/switch/bin/aarch64-none-elf-pkg-config'
check('wrappers: missing uam runs nxtools', '"$KPNX_NXTOOLS" uam "$@"' in uam.read_text())
check('wrappers: real tools untouched', (dkp / 'tools/bin/elf2nro').read_bytes() == b'\x7fELF')
check('wrappers: pkg-config stub only without a system pkg-config',
      ('KPNX_NXTOOLS' in pc.read_text()) != bool(k.shutil.which('pkg-config')))
env = dict(os.environ, KPNX_PYTHON=sys.executable, KPNX_NXTOOLS=str(AIO / 'pipeline/nxtools.py'))
r = subprocess.run([str(uam)], env=env, capture_output=True, text=True)
check('wrapper executes nxtools (uam usage message)', 'uam: -o <out>' in r.stderr)
(dkp / 'tools/bin/nacptool').unlink()
with contextlib.redirect_stdout(io.StringIO()):
    tools.install_wrappers()
r = subprocess.run([str(dkp / 'tools/bin/nacptool'), '--create', 'N', 'A', '1.0', str(tmp / 'x.nacp')], env=env)
check('wrapper nacptool writes a 0x4000-byte NACP', r.returncode == 0 and (tmp / 'x.nacp').stat().st_size == 0x4000)

# ---- fix_devkitpro prefix rewrite
(dkp / 'cmake/Platform').mkdir(parents=True)
(dkp / 'cmake/dkp-initialize-path.cmake').write_text('set(X /opt/devkitpro)\n')
(dkp / 'cmake/Platform/NintendoSwitch.cmake').write_text('# none\n')
(dkp / 'portlibs/switch/lib/pkgconfig').mkdir(parents=True)
(dkp / 'portlibs/switch/lib/pkgconfig/z.pc').write_text('prefix=/opt/devkitpro/portlibs/switch\n')
mk('devkitA64/bin/aarch64-none-elf-g++', b'\x7fELF/opt/devkitpro')
pc.write_text('#!/bin/sh\nexec pkg-config /opt/devkitpro\n')
tools.fix_devkitpro()
check('fix: .cmake rewritten', str(dkp) in (dkp / 'cmake/dkp-initialize-path.cmake').read_text())
check('fix: .pc rewritten', str(dkp) in (dkp / 'portlibs/switch/lib/pkgconfig/z.pc').read_text())
check('fix: pkg-config script rewritten, ELF untouched', str(dkp) in pc.read_text()
      and (dkp / 'devkitA64/bin/aarch64-none-elf-g++').read_bytes() == b'\x7fELF/opt/devkitpro')

# ---- manifest overlay, CMake command, runner environment
windows = json.loads((AIO / 'manifest/tools.json').read_text(encoding='utf-8'))
linux = {n: s for n, s in json.loads((AIO / 'manifest/tools-linux.json').read_text(encoding='utf-8')).items() if n[0] != '_'}
check('manifest: overlay replaces the tools', all(manifest[n] == s for n, s in linux.items()) and set(linux) == set(k.Tools.LOCAL))
check('manifest: every Linux download pinned', all(s.get('sha256') and s.get('size') for s in linux.values()))
check('manifest: other entries kept from tools.json', all(manifest[n] == windows[n] for n in windows if n not in linux))
ws = tmp / 'ws'
run = k.Runner(tools, ws)
cmd = [str(c) for c in k.cmake_configure_cmd(run, 'base', ws / 'build/x', ws / 'tr')]
check('cmake: no .exe anywhere', not any('.exe' in c for c in cmd))
check('cmake: GNU ld as CMAKE_LINKER', any(c.startswith('-DCMAKE_LINKER=') and c.endswith('aarch64-none-elf-ld') for c in cmd))
path = run.env['PATH'].split(os.pathsep)
check('runner env: PATH has llvm, dkp tools and system dirs', path[0].endswith('llvm/bin')
      and str(dkp / 'tools/bin') in path and '/usr/bin' in run.env['PATH'])
check('runner env: DEVKITPRO and shim vars', run.env['DEVKITPRO'] == str(dkp) and run.env['KPNX_NXTOOLS'].endswith('nxtools.py'))

# ---- zstd: Python 3.14's module or the zstd program
try:
    check('zstd: produced a zstd frame', k.zstd_compress(os.urandom(1000) + b'A' * 100000)[:4] == b'\x28\xb5\x2f\xfd')
except k.Failure as e:
    check('zstd: clear failure without a compressor', 'no zstd compressor' in str(e))

# ---- progress output: plain lines in 10% steps, no "@@"
buf = io.StringIO()
with contextlib.redirect_stdout(buf):
    for i in range(0, 101, 5):
        k.emit(progress='download', item='x', done=i * 1000000, total=100000000)
    k.emit(stage='a', title='b')
lines = buf.getvalue().splitlines()
check('emit: 11 plain progress lines', len(lines) == 11 and not any('@@' in l for l in lines))

# ---- builder/link-switch.sh from the checkout
ws2 = tmp / 'ws2'; (ws2 / 'builder').mkdir(parents=True)
k.copy_link_script(ws2)
check('link-switch.sh copied', (ws2 / 'builder/link-switch.sh').read_bytes() == (AIO.parent / 'builder/link-switch.sh').read_bytes())
k.HERE = tmp / 'no-checkout/aio/pipeline'
try:
    k.copy_link_script(ws2)
    check('clear error outside a checkout', False)
except k.Failure as e:
    check('clear error outside a checkout', 'git checkout' in str(e))

print('\n%d/%d passed' % (sum(ok), len(ok)))
sys.exit(0 if all(ok) else 1)
