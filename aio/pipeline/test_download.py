"""python aio/pipeline/test_download.py: Retro WFC's server dropping connections, or being away, must not fail a build."""
import contextlib
import hashlib
import socket
import struct
import sys
import tempfile
import threading
import urllib.error
import zipfile
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).parent))   # the builder's own Python doesn't do this itself
import kpnx_aio  # noqa: E402

kpnx_aio.time.sleep = lambda s: None
kpnx_aio.emit = lambda **k: None
seen = []


def serve(listener, drop, reply):
    while True:
        try:
            c, _ = listener.accept()
        except OSError:   # the test is done with it
            return
        seen.append(c.recv(65536))
        if len(seen) <= drop:
            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('hh', 1, 0))   # close with a reset
        else:
            c.sendall(reply)
        c.close()


@contextlib.contextmanager
def server(drop, reply):
    """The address of a server that resets its first `drop` connections, then answers."""
    seen.clear()
    with socket.create_server(('127.0.0.1', 0)) as listener:
        threading.Thread(target=serve, args=(listener, drop, reply), daemon=True).start()
        yield f'http://127.0.0.1:{listener.getsockname()[1]}/payload'


def ok(body):
    return b'HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n' % len(body) + body


def result(call):
    try:
        return call().read_bytes()
    except (OSError, kpnx_aio.Failure) as e:
        return type(e)


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)

    def fetch(drop, reply):
        with server(drop, reply) as url:
            return result(lambda: kpnx_aio.download(url, tmp / 'f')), len(seen)

    assert fetch(0, ok(b'data')) == (b'data', 1)
    assert fetch(11, ok(b'data')) == (b'data', 12), 'eleven dropped connections, then an answer'
    assert fetch(99, b'') == (ConnectionResetError, 12), 'gives up after twelve'
    assert fetch(0, b'HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n') == \
        (urllib.error.HTTPError, 1), 'an answer is final, even an error'

    # The Retro Rewind part of a build, with a stand-in for the signature check.
    run = SimpleNamespace(ws=tmp / 'ws', t=SimpleNamespace(dl=tmp / 'downloads'))
    check = run.ws / 'ref/kartpad-main/builder/kartpad_builder/retro_rewind.py'
    check.parent.mkdir(parents=True)
    check.write_text("def validate_rwfc_payload(path, prov):\n    assert path.read_bytes().startswith(b'signed')\n")
    run.t.dl.mkdir()
    with zipfile.ZipFile(run.t.dl / 'rr.zip', 'w') as z:
        z.writestr('RetroRewind6/Binaries/Code.pul', 'code')
    spec = {'version': '1', 'url': 'http://unused/rr.zip', 'size': None, 'code_pul_sha256': hashlib.sha256(b'code').hexdigest(),
            'sha256': kpnx_aio.sha256_file(run.t.dl / 'rr.zip')}

    def payload(drop, reply):
        with server(drop, reply) as url:
            return result(lambda: kpnx_aio.rr_inputs(run, {**spec, 'payload_url': url})[2])

    assert payload(99, b'') is ConnectionResetError, 'no copy to fall back on'
    assert payload(0, ok(b'signed 1')) == b'signed 1'
    assert payload(99, b'') == b'signed 1', 'their server is away: the last copy'
    assert payload(0, ok(b'an error page')) is kpnx_aio.Failure
    assert payload(99, b'') == b'signed 1', 'only a checked one is kept'
    assert payload(0, ok(b'signed 2')) == b'signed 2', 'a new one replaces it'
    assert payload(99, b'') == b'signed 2'
print('all passed')
