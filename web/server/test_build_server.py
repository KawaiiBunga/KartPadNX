#!/usr/bin/env python3
"""Self-test for build_server.py: disc header parsing, and a full upload -> build -> download run
against a fake pipeline. No disc or real build needed.

  python web/server/test_build_server.py
"""
import concurrent.futures
import io
import json
import os
import socket
import zipfile
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import build_server  # noqa: E402

FAKE_PIPELINE = r'''
import argparse, json, pathlib, time
ap = argparse.ArgumentParser()
ap.add_argument('--out'); ap.add_argument('--disc'); ap.add_argument('--data'); ap.add_argument('--rr', action='store_true')
ap.add_argument('--nro-only', action='store_true')
a, _ = ap.parse_known_args()
out = pathlib.Path(a.out)
disc = pathlib.Path(a.disc)
if not a.nro_only:
    (out / 'switch/kartpad/data/sys').mkdir(parents=True, exist_ok=True)
    (out / 'switch/kartpad/data/sys/boot.bin').write_bytes(b'BOOT' * 256)
    (out / 'INSTALL.txt').write_text('copy to SD')
print('@@' + json.dumps({'stage': 'build-base', 'title': 'Compiling'}), flush=True)
print('fake log line', flush=True)
print(r'reading C:\Users\someone\KartPadNX\private\web-builder\jobs\x\upload.iso from 192.168.1.165:5000 and fe80:0:0:0:1:2:3:4', flush=True)
print('@@' + json.dumps({'progress': 'x', 'done': 1, 'total': 2}), flush=True)
print('@@' + json.dumps({'rr_version': '9.9.9' if a.rr else None}), flush=True)
nro = pathlib.Path(a.out) / 'switch/mkw-launcher.nro'
nro.parent.mkdir(parents=True, exist_ok=True)
nro.write_bytes(b'NRO0' + ((disc / 'main.dol') if disc.is_dir() else disc).read_bytes()[:16])
'''


def header(game=b'RMCP01', rev=0):
    h = bytearray(0x80)
    h[:6], h[7], h[0x18:0x1C] = game, rev, bytes.fromhex('5D1C9EA3')
    return bytes(h)


def check(cond, what):
    print(('PASS ' if cond else 'FAIL ') + what)
    if not cond:
        global FAILED
        FAILED = True


FAILED = False


def call(base, method, path, token=None, body=None, data=None):
    headers = {'X-Job-Token': token} if token else {}
    if body is not None:
        data, headers['Content-Type'] = json.dumps(body).encode(), 'application/json'
    req = urllib.request.Request(base + path, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req) as r:
            raw = r.read()
            return r.status, (json.loads(raw) if r.headers['Content-Type'] == 'application/json' else raw)
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read())


def main():
    tmp = Path(tempfile.mkdtemp())
    # Header parsing for each container.
    iso = tmp / 'game.iso'
    iso.write_bytes(header() + bytes(70 << 20))            # three 32 MiB chunks
    wbfs = tmp / 'game.wbfs'
    wbfs.write_bytes(b'WBFS' + bytes(4) + bytes([9]) + bytes(512 - 9) + header())
    rvz = tmp / 'game.rvz'
    rvz.write_bytes(b'RVZ\x01' + bytes(0x58 - 4) + header() + bytes(64))
    bad = tmp / 'usa.iso'
    bad.write_bytes(header(b'RMCE01') + bytes(1024))
    rev1 = tmp / 'rev1.iso'
    rev1.write_bytes(header(rev=1) + bytes(1024))
    check(build_server.disc_problem(iso) is None, 'ISO RMCP01 rev 0 accepted')
    check(build_server.disc_problem(wbfs) is None, 'WBFS header found in sector 1')
    check(build_server.disc_problem(rvz) is None, 'RVZ disc header found at 0x58')
    check('RMCE01' in (build_server.disc_problem(bad) or ''), 'NTSC disc refused')
    check('revision 1' in (build_server.disc_problem(rev1) or ''), 'revision 1 refused')

    fake = tmp / 'fake_pipeline.py'
    fake.write_text(FAKE_PIPELINE)
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    server = subprocess.Popen([sys.executable, str(HERE / 'build_server.py'), '--work', str(tmp / 'work'),
                               '--origin', 'https://example.github.io', '--port', str(port), '--python', sys.executable,
                               '--pipeline', str(fake), '--', '--fake'])
    base = f'http://127.0.0.1:{port}'
    try:
        for _ in range(50):
            try:
                code, st = call(base, 'GET', '/api/status')
                break
            except OSError:
                time.sleep(0.2)
        check(code == 200 and st['ok'], 'status endpoint up')

        code, r = call(base, 'POST', '/api/jobs', body={'name': 'x.zip', 'size': 10})
        check(code == 400, 'non-disc file name refused')
        code, job = call(base, 'POST', '/api/jobs', body={'name': 'game.iso', 'size': iso.stat().st_size, 'rr': True})
        check(code == 201, 'job created')
        jid, tok, chunk = job['id'], job['token'], job['chunk']
        code, _ = call(base, 'GET', f'/api/jobs/{jid}', token='wrong')
        check(code == 404, 'wrong token refused')
        data = iso.read_bytes()
        n = (len(data) + chunk - 1) // chunk
        code, r = call(base, 'PUT', f'/api/jobs/{jid}/upload?offset=5', tok, data=data[:10])
        check(code == 409 and r['missing'] == list(range(n)), 'misaligned piece refused, missing list returned')
        code, _ = call(base, 'POST', f'/api/jobs/{jid}/start', tok)
        check(code == 409, 'start refused before the upload is complete')
        # The last piece first, then the rest in parallel (as the site does), one of them twice.
        last = (n - 1) * chunk
        call(base, 'PUT', f'/api/jobs/{jid}/upload?offset={last}', tok, data=data[last:])
        code, s = call(base, 'GET', f'/api/jobs/{jid}', tok)
        check(s['missing'] == list(range(n - 1)) and s['received'] == len(data) - last, 'status lists the missing pieces')
        with concurrent.futures.ThreadPoolExecutor(6) as pool:
            codes = list(pool.map(lambda i: call(base, 'PUT', f'/api/jobs/{jid}/upload?offset={i * chunk}', tok,
                                                 data=data[i * chunk:(i + 1) * chunk])[0], list(range(n - 1)) + [0]))
        code, s = call(base, 'GET', f'/api/jobs/{jid}', tok)
        check(all(c == 200 for c in codes) and s['missing'] == [] and s['received'] == len(data),
              f'{n} pieces in any order and in parallel, a repeated one accepted')
        code, r = call(base, 'POST', f'/api/jobs/{jid}/start', tok)
        check(code == 200, 'build queued')
        for _ in range(100):
            code, s = call(base, 'GET', f'/api/jobs/{jid}', tok)
            if s['state'] in ('done', 'failed'):
                break
            time.sleep(0.2)
        check(s['state'] == 'done' and s['rr_version'] == '9.9.9' and 'fake log line' in s['log'],
              f'build finished with RR version and log ({s["state"]} {s["error"]})')
        leaked = json.dumps(s)
        check('someone' not in leaked and '192.168' not in leaked and 'fe80' not in leaked
              and 'reading <path>' in s['log'],
              'paths and IP addresses are scrubbed from what players see')
        code, t = call(base, 'POST', f'/api/jobs/{jid}/ticket', tok)
        check(code == 200 and t['url'].startswith('/api/download/'), 'one-time download link issued')
        code, raw = call(base, 'GET', t['url'])
        z = zipfile.ZipFile(io.BytesIO(raw))
        check(code == 200 and sorted(z.namelist()) == ['INSTALL.txt', 'switch/kartpad/data/sys/boot.bin',
                                                       'switch/mkw-launcher.nro']
              and z.read('switch/mkw-launcher.nro') == b'NRO0' + data[:16] and z.testzip() is None,
              'download is the whole SD card folder as a valid zip')
        boot = z.getinfo('switch/kartpad/data/sys/boot.bin')
        check(boot.compress_size < boot.file_size, 'and compressed')
        code, _ = call(base, 'GET', t['url'])
        check(code == 404, 'a download link works only once')
        check(not (tmp / 'work/jobs' / jid / 'upload.iso').exists(), 'upload deleted after the build')

        code, job2 = call(base, 'POST', '/api/jobs', body={'name': 'usa.iso', 'size': bad.stat().st_size})
        call(base, 'PUT', f'/api/jobs/{job2["id"]}/upload?offset=0', job2['token'], data=bad.read_bytes())
        code, r = call(base, 'POST', f'/api/jobs/{job2["id"]}/start', job2['token'])
        check(code == 400 and 'RMCE01' in r['error'], 'wrong disc refused at start, before any build')
    finally:
        server.terminate()
        server.wait()
    device_jobs(tmp, fake)
    print('FAILED' if FAILED else 'All web builder tests passed.')
    return 1 if FAILED else 0


def device_jobs(tmp, fake):
    """The launcher's update: main.dol + StaticR.rel in, launcher NRO (with its hash) out. In-process,
    so the two expected hashes can be those of stand-in files."""
    import hashlib
    import threading
    dol, rel = b'DOL' * 1000, b'REL' * 1000
    build_server.CODE_FILES = {'main.dol': hashlib.sha256(dol).hexdigest(), 'StaticR.rel': hashlib.sha256(rel).hexdigest()}
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    threading.Thread(target=build_server.main, daemon=True, args=([
        '--work', str(tmp / 'work2'), '--origin', 'https://example.github.io', '--port', str(port),
        '--python', sys.executable, '--pipeline', str(fake), '--', '--fake'],)).start()
    base = f'http://127.0.0.1:{port}'
    for _ in range(50):
        try:
            call(base, 'GET', '/api/status')
            break
        except OSError:
            time.sleep(0.2)
    code, job = call(base, 'POST', '/api/device-jobs', body={'rr': True, 'launcher': '0.6.1'})
    check(code == 201 and job['files'] == ['StaticR.rel', 'main.dol'], 'device job created')
    code, r = call(base, 'POST', '/api/device-jobs', body={'rr': True})
    check(code == 409 and r['error'] == build_server.OLD_LAUNCHER and 'id' not in r,
          'a launcher before 0.6.1 is told to update by hand')
    jid, tok = job['id'], job['token']
    code, _ = call(base, 'PUT', f'/api/jobs/{jid}/file/boot.bin', tok, data=b'x')
    check(code == 409, 'only main.dol and StaticR.rel accepted')
    code, s = call(base, 'PUT', f'/api/jobs/{jid}/file/main.dol', tok, data=dol)
    check(code == 200 and s['state'] == 'uploading', 'main.dol accepted, waiting for StaticR.rel')
    code, _ = call(base, 'GET', f'/api/jobs/{jid}/nro', tok)
    check(code == 409, 'no NRO before the build')
    code, s = call(base, 'PUT', f'/api/jobs/{jid}/file/StaticR.rel', tok, data=rel)
    check(code == 200 and s['state'] in ('queued', 'building', 'done'), 'both files in: build queued')
    for _ in range(100):
        code, s = call(base, 'GET', f'/api/jobs/{jid}', tok)
        if s['state'] in ('done', 'failed'):
            break
        time.sleep(0.2)
    want = b'NRO0' + dol[:16]
    check(s['state'] == 'done' and s['rr_version'] == '9.9.9' and s['version'] == 'local checkout'
          and s['nro_size'] == len(want) and s['nro_sha256'] == hashlib.sha256(want).hexdigest(),
          f'device build done with version, size and hash ({s["state"]} {s["error"]})')
    out = tmp / 'work2/jobs' / jid / 'out'
    check(not (out / 'INSTALL.txt').exists(), 'built with --nro-only (no SD card game files)')
    code, raw = call(base, 'GET', f'/api/jobs/{jid}/nro', tok)
    check(code == 200 and raw == want, 'NRO download')
    check(not (tmp / 'work2/jobs' / jid / 'code').exists(), 'uploaded code files deleted after the build')
    code, job2 = call(base, 'POST', '/api/device-jobs', body={'rr': False, 'launcher': '0.6.1'})
    code, r = call(base, 'PUT', f'/api/jobs/{job2["id"]}/file/main.dol', job2['token'], data=b'other game')
    code2, s2 = call(base, 'GET', f'/api/jobs/{job2["id"]}', job2['token'])
    check(code == 400 and 'RMCP01' in r['error'] and s2['state'] == 'failed', 'another game version refused')
    shared_files()


def shared_files():
    """Builds store the files they have in common once, and stay whole when the other one is deleted."""
    def build(**files):
        j = build_server.new_job('x.iso', 1, True)
        j.update(state='done', out=j['dir'] / 'out')
        (j['out'] / 'sub').mkdir(parents=True)
        for name, text in files.items():
            (j['out'] / 'sub' / name).write_text(text)
        build_server.share_files(j)
        return j

    old = build(same='game file', changed='mod A')
    new = build(same='game file', changed='mod B', added='x')
    one = lambda name: os.path.samefile(old['out'] / 'sub' / name, new['out'] / 'sub' / name)
    check(one('same') and not one('changed'), 'two builds store the same file once, a different one twice')
    build_server.shutil.rmtree(old['dir'])
    text = lambda j: {p.name: p.read_text() for p in j['out'].rglob('*') if p.is_file()}
    check(text(new) == {'same': 'game file', 'changed': 'mod B', 'added': 'x'}, 'deleting one build leaves the other whole')
    check(text(build(same='game file', changed='mod A')) == {'same': 'game file', 'changed': 'mod A'},
          'a build that just expired is skipped')


if __name__ == '__main__':
    sys.exit(main())
